"""Anaheim Automation's Magento product search and CAD/datasheet downloads.

The canonical host is non-www. Customer login uses the user's native Chrome
session; public search results and direct downloads do not require a login.
"""
from __future__ import annotations

import html
import re

from .. import session as _session
from . import abs_url, fail, login_required, make_hit, own_address, quote_query, register, source_failure
from ._rendered_cards import first, parse
from ._retail import _price, _stock, card_image
from .maxon import MotorAdapter, _card_fragments, _strip_tags

SITE = "anaheimautomation"
BASE_URL = "https://anaheimautomation.com"
POST_LOGIN_URL = BASE_URL + "/customer/account/"
LOGIN_URL = BASE_URL + "/customer/account/login/"
# Magento's reCAPTCHA requires an unautomated, user-driven sign-in.
NATIVE_CHROME_LOGIN = True
SEARCH_URL_TMPL = BASE_URL + "/catalogsearch/result/?q={query}"
LICENSE_NOTE = (
    "Anaheim Automation CAD models and datasheets are fetched under the "
    "user's own authenticated Anaheim Automation session for their own "
    "engineering use and are not redistributed. This adapter downloads only "
    "under the user's own authenticated Anaheim Automation session. See "
    "contracts/license_debt.md."
)
_LOGIN_WALL_MARKERS = (
    "Customer Login", 'id="login-form"', 'class="form form-login"',
    "Please sign in to download", "reCAPTCHA verification failed", "Invalid Form Key",
)


def is_logged_in(content: str | None, url: str = "") -> bool:
    """Recognize the account dashboard or Magento's signed-in customer menu."""
    u = (url or "").lower()
    if any(frag in u for frag in (
        "/customer/account/login", "/customer/account/create",
        "/customer/account/forgotpassword", "/customer/ajax/login",
    )):
        return False
    if "/customer/account" in u and "/login" not in u:
        return True
    hay = content or ""
    return bool(re.search(r'class="[^"]*customer-welcome', hay, re.I)
                or re.search(r'href="[^"]*customer/account/logout', hay, re.I)
                or "Log Out" in hay or "Sign Out" in hay)


_RESULT_RE = re.compile(
    r'<a\b(?=[^>]*\bclass\s*=\s*["\'][^"\']*\bproduct-item-link\b)'
    r'(?=[^>]*\bhref\s*=\s*["\'](?P<href>[^"\']+)["\'])[^>]*>(?P<title>.*?)</a\s*>',
    re.IGNORECASE | re.DOTALL)
_PRICE_RE = re.compile(
    r'<[^>]*(?=[^>]*\bdata-price-type\s*=\s*["\']finalPrice["\'])'
    r'(?=[^>]*\bdata-price-amount\s*=\s*["\'](?P<price>[\d.,]+)["\'])[^>]*>', re.I)
_SKU_RE = re.compile(r'\bdata-(?:product-)?sku\s*=\s*["\']([^"\']+)["\']', re.I)
_MPN_RE = re.compile(r'\bdata-(?:product-)?mpn\s*=\s*["\']([^"\']+)["\']', re.I)
_STOCK_RE = re.compile(r'\bdata-stock-qty\s*=\s*["\']([^"\']+)["\']', re.I)
_CURRENCY_RE = re.compile(r'\bdata-(?:price-)?currency(?:-code)?\s*=\s*["\']([A-Z]{3})["\']', re.I)


def _tiles(content: str, base: str) -> list[dict]:
    """The series a search for a kind of product leads to ("stepper motor")."""
    hits = []
    for tile in parse(content).find_all(lambda n: n.has_class("block-grid-item")):
        link = first(tile, lambda n: n.has_class("block-grid-item-link"))
        title = first(tile, lambda n: n.has_class("block-grid-item-title") or n.has_class("block-grid-item-info-title"))
        facts = first(tile, lambda n: n.has_class("block-grid-item-info-description"))
        image = first(tile, lambda n: n.tag == "img")
        url = abs_url(base, link.attrs.get("href")) if link else None
        if not url or not title or not title.text():
            continue
        points = [item.text() for item in facts.find_all(lambda n: n.tag == "li")] if facts else []
        hits.append(make_hit(SITE, title=title.text(), url=url, kind="series", manufacturer="Anaheim Automation",
                             thumbnail=image.attrs.get("src") if image else None,
                             extra={"description": ", ".join(points), "lists_parts": True}))
    return hits


def _series_rows(content: str, base: str) -> list[dict]:
    """The parts in a series page's table, with the values its columns give."""
    hits = []
    for row in parse(content).find_all(lambda n: n.tag == "tr" and n.has_class("block-table-row")):
        link, facts, price = None, [], None
        for cell in row.find_all(lambda n: n.tag == "td"):
            label = first(cell, lambda n: n.has_class("block-table-cell-title"))
            name = label.text().removeprefix("Sort by ").strip() if label else ""
            # The label is repeated in every cell, for narrow screens.
            value = " ".join(child.text() for child in cell.children
                             if not isinstance(child, str) and child is not label).strip()
            if cell.has_class("block-table-cell-name"):
                link = first(cell, lambda n: n.tag == "a" and not n.has_class("sorter"))
            elif cell.has_class("block-table-cell-price"):
                price = _price(amount.group(1)) if (amount := re.search(r"\$\s*([\d,.]+)", value)) else None
            elif name and value and "add to cart" not in value.lower():
                facts.append(f"{name} {value}")
        url = abs_url(base, link.attrs.get("href")) if link else None
        if not url or not link.text():
            continue
        hits.append(make_hit(SITE, title=link.text(), url=url, sku=link.text(), mpn=link.text(),
                             manufacturer="Anaheim Automation", price=price,
                             currency="USD" if price is not None else None,
                             extra={"description": ", ".join(facts)} if facts else None))
    return hits


class AnaheimAutomationAdapter(MotorAdapter):
    key = SITE
    opens_addresses = True
    license_note = LICENSE_NOTE
    login_markers = _LOGIN_WALL_MARKERS
    LOGIN_URL = LOGIN_URL
    BASE_URL = BASE_URL
    NATIVE_CHROME_LOGIN = NATIVE_CHROME_LOGIN
    _LOGIN_WALL_MARKERS = _LOGIN_WALL_MARKERS

    def is_logged_in(self, content: str | None, url: str = "") -> bool:
        return is_logged_in(content, url)

    def search(self, query: str) -> list[dict]:
        url = own_address(query, "anaheimautomation.com") or SEARCH_URL_TMPL.format(query=quote_query(query))
        result = _session.browser_fetch(url, SITE)
        if not result.get("ok"):
            return [source_failure(SITE, "search", result, url=url)]
        content = result.get("content") or ""
        base = result.get("final_url") or url
        # Magento embeds a login dialog even on public search pages.
        wall = self._page_failure("search", base, content, check_login=False)
        if wall:
            return [wall]
        # A card owns its own image and price; the fallback accepts old title-only markup.
        cards = _card_fragments(content)
        fragments = cards or [m.group(0) for m in _RESULT_RE.finditer(content)]
        hits = []
        seen = set()
        for card in fragments:
            match = _RESULT_RE.search(card)
            if not match:
                continue
            product_url = abs_url(base, html.unescape(match.group("href")))
            title = _strip_tags(match.group("title"))
            if not product_url or not title or product_url in seen:
                continue
            seen.add(product_url)
            sku_match, mpn_match = _SKU_RE.search(card), _MPN_RE.search(card)
            sku = html.unescape(sku_match.group(1)).strip() if sku_match else None
            mpn = html.unescape(mpn_match.group(1)).strip() if mpn_match else None
            # Magento's live cards use the manufacturer part number as the complete title.
            if re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_.-]*', title) and re.search(r'\d', title):
                sku, mpn = sku or title, mpn or title
            amount = _PRICE_RE.search(card)
            price = _price(amount.group("price")) if amount else None
            curr = _CURRENCY_RE.search(card)
            currency = curr.group(1).upper() if curr else ("USD" if price is not None and "$" in card else None)
            stock_match = _STOCK_RE.search(card)
            hits.append(make_hit(SITE, title=title, url=product_url, kind="product",
                                 sku=sku, mpn=mpn, manufacturer="Anaheim Automation",
                                 price=price, currency=currency,
                                 stock=_stock(stock_match.group(1)) if stock_match else None,
                                 thumbnail=card_image(card, base)))
        hits = hits or _series_rows(content, base) or _tiles(content, base)
        if not hits and not re.search(r"(?:no results|no products found|search returned no results|0 results)",
                                      content, re.I):
            if (re.search(r"/customer/(?:account|ajax)/login(?:[/?#]|$)", base, re.I)
                    or re.search(r"<(?:title|h1)\b[^>]*>\s*(?:customer\s+login|sign\s+in|log\s+in)\b",
                                 content, re.I)
                    or re.search(r"please sign in to (?:view|continue|download)|you must be logged in",
                                 content, re.I)):
                question = login_required(SITE, base)
                return [fail(SITE, "search", "login_required", question["hint"], url=base,
                             ask_user=question.get("ask_user"))]
            return [fail(SITE, "search", "parse_failed", "No recognizable product cards were found.", url=url)]
        return hits


ADAPTER = register(AnaheimAutomationAdapter())
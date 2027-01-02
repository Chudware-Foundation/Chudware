"""services/browser/adapters/servocity.py — ServoCity source adapter (Parts Library V2).

ServoCity (servocity.com) is the maker of the goBILDA and Actobotics structural +
motion robotics ecosystems — channel, brackets, hubs, shafts, gearmotors, servos —
and a key student-robotics (FTC/FRC) structural + motion sourcing site. Open catalog:
neither the search nor the STEP files need an account (checked 2027-01-02). Challenge
pages are reported, never solved.

Every page carries its data as JSON (``window.jsContext``): a product page one
``product``, a category page its ``products``. The custom field ``download_… STEP File``
names the ZIP with the STEP model. A search card whose SKU starts with ``rd-`` opens a
category page, not a product.

INVESTIGATION (search "gearmotor", HTTP 200, ~568KB static HTML): ServoCity is a
BigCommerce (Stencil) store whose search box is skinned by the Searchanise
("snize") widget. The static HTML carries BOTH ~100 ``card-title`` elements AND a
``snize-no-products-found`` marker — so the honest question is which is real. It
resolves cleanly in favour of the server HTML:

  * The 100 product cards are the ACTUAL server-rendered BigCommerce Stencil
    search grid — each a ``<li class="product">`` wrapping
    ``<a class="card" data-card-type="product" href=".../slug/?searchid=...&search_query=gearmotor" title="Premium N20 Gear Motor ...">``.
    The hrefs are search-scoped product URLs and the ``title=`` attribute is the
    real product name (the ``card-title`` div holds only the variant label,
    e.g. "900 RPM"). Every card names a real gearmotor matching the query, and
    all 100 carry a ``.price--withoutTax`` price ($12.99, …).
  * ``snize-no-products-found`` appears ONLY inside a Searchanise JS template
    string (``$(...).append(`<li class="snize-no-products-found">…`)``) — a dormant
    autocomplete-dropdown placeholder, never rendered on this page.

So :meth:`parse_search` is overridden to read the Stencil product grid directly
(no JS render needed). We deliberately do NOT lean on the default JSON-LD path:
this search page ships zero JSON-LD ``Product`` blocks.

This adapter never redistributes or LLM-generates page content — only a small
price/link record copied with provenance (source URL + fetch timestamp). See
LICENSE_NOTE.

v1 best-effort; parser verified offline against a saved live search page.
"""
from __future__ import annotations

import html
import json
import re
from urllib.parse import parse_qsl, quote, urljoin, urlsplit

from .. import session as _session
from ._retail import RetailAdapter, _strip_tags, card_image, priced
from . import abs_url, fail, make_hit, model_selection_question, own_address, register, source_failure

SITE = "servocity"
BASE_URL = "https://www.servocity.com"
SEARCH_URL_TMPL = BASE_URL + "/search.php?search_query={query}"
LICENSE_NOTE = (
    "ServoCity (goBILDA / Actobotics) product data is reference-only link-out "
    "commerce data. This adapter never redistributes or LLM-generates page "
    "content — only a small price/link record copied with provenance (source URL "
    "+ fetch timestamp) for the user's own engineering reference. See "
    "contracts/license_debt.md."
)

# Narrow markers: ServoCity's public search page shows a "Sign in" account link
# in its header chrome, so we key off login-FORM / hard-wall markers only, never
# the generic word — otherwise every open catalog page would false-wall.
_LOGIN_WALL_MARKERS = ('id="login"', "Please sign in to view", "You must be logged in")
_CHALLENGE_MARKERS = ("Access Denied", "Reference #", "Pardon Our Interruption",
                      "Attention Required", "cf-error-details")

# Each server-rendered BigCommerce Stencil product card. The whole card is an
# <a class="card" ...> anchor; the real product name lives in its title= attr,
# not the card-title <div> (which holds only the variant label like "900 RPM").
_CARD_RE = re.compile(
    r'<a\b[^>]*\bclass="[^"]*\bcard\b[^"]*"[^>]*>', re.IGNORECASE | re.DOTALL
)
_HREF_RE = re.compile(r'\bhref="([^"]+)"', re.IGNORECASE)
_TITLE_ATTR_RE = re.compile(r'\btitle="([^"]+)"', re.IGNORECASE)
# li.product block boundaries — one product card each.
_LI_SPLIT_RE = re.compile(r'(?=<li\b[^>]*class="[^"]*\bproduct\b)', re.IGNORECASE)
_PRICE_RE = re.compile(
    r'class="price\s+price--withoutTax\s*"[^>]*>(.*?)</span>',
    re.IGNORECASE | re.DOTALL,
)
_CARD_TITLE_RE = re.compile(r'card-title[^>]*>(.*?)</', re.IGNORECASE | re.DOTALL)


_CONTEXT_RE = re.compile(r'window\.jsContext = JSON\.parse\((".*?")\);', re.S)


def _page_data(content: str) -> dict:
    """The page's own data: ``{"product": …}`` or ``{"category": {"products": […]}}``."""
    match = _CONTEXT_RE.search(content or "")
    try:
        data = json.loads(json.loads(match.group(1))) if match else {}
    except ValueError:
        return {}
    return data if isinstance(data, dict) else {}


def _fields(product: dict) -> dict[str, str]:
    return {str(field.get("name")): str(field.get("value") or "") for field in product.get("custom_fields") or []
            if isinstance(field, dict)}


def _step_url(product: dict) -> str | None:
    value = next((value for name, value in _fields(product).items()
                  if name.startswith("download_") and "STEP" in name.upper()), None)
    return abs_url(BASE_URL, quote(value, safe="/:%")) if value else None


def _offer(value, title: str) -> dict:
    """ServoCity sells single pieces, except what its name calls "… - 2 Pack"."""
    pack = re.search(r"\b(\d+)[ -]Pack\b", title, re.I)
    return priced(value, f"per pack of {pack[1]}" if pack else "each")


def _listed(content: str, page_url: str) -> list[dict]:
    """The products of a category page, narrowed by the filters in its address (``?filter_bore=5mm``)."""
    category = _page_data(content).get("category")
    products = [p for p in (category or {}).get("products") or [] if isinstance(p, dict) and p.get("url") and p.get("name")]
    for name, value in parse_qsl(urlsplit(page_url).query):
        if name.startswith("filter_"):
            # A whole value: "5mm" is neither "25mm" nor "0.5mm".
            exact = re.compile(rf"(?<![\d.]){re.escape(value)}(?!\w)")
            products = [p for p in products if exact.search(_fields(p).get(name, ""))] or products
    hits = []
    for product in products:
        sku, price = str(product.get("sku") or ""), (product.get("price") or {}).get("without_tax") or {}
        group, step = sku.startswith("rd-"), _step_url(product)
        facts = [f"{name.removeprefix('spec_')}: {value}" for name, value in _fields(product).items()
                 if name.startswith("spec_")]
        hits.append(make_hit(
            SITE, title=product["name"], url=product["url"], kind="series" if group else "product",
            sku=None if group else sku, manufacturer=((product.get("brand") or {}).get("name") or "").rstrip("\u00ae"),
            currency=None if group else price.get("currency"),
            thumbnail=((product.get("image") or {}).get("data") or "").replace("{:size}", "318x318") or None,
            model_available=True if step else None, model_formats=["step"] if step else [],
            extra={"description": ", ".join(facts), "lists_parts": group,
                   **({} if group else _offer(price.get("value"), product["name"]))}))
    return hits


class ServocityAdapter(RetailAdapter):
    key = SITE
    opens_addresses = True
    cad_acquisition = True
    currency = "USD"
    base_url = BASE_URL
    search_url_tmpl = SEARCH_URL_TMPL
    license_note = LICENSE_NOTE
    login_wall_markers = _LOGIN_WALL_MARKERS
    challenge_markers = _CHALLENGE_MARKERS

    def search_url(self, query: str) -> str:
        return own_address(query, "servocity.com") or super().search_url(query)

    def parse_search_page(self, content: str, final_url: str) -> list[dict]:
        return _listed(content, final_url) or self.parse_search(content)

    def acquire(self, result: dict) -> dict:
        """The STEP model of a product; without one, its datasheet."""
        url = result.get("url") or ""
        if not own_address(url, "servocity.com"):
            return super().acquire(result)
        page = _session.browser_fetch(url, SITE)
        if not page.get("ok"):
            return source_failure(SITE, "acquire", page, url=url)
        content = page.get("content") or ""
        data = _page_data(content)
        product = data.get("product")
        if not isinstance(product, dict):
            parts = [hit["url"] for hit in _listed(content, url)]
            if parts:
                return {**fail(SITE, "acquire", "unsupported", "This page lists several parts. Choose one.", url=url,
                               ask_user=model_selection_question(SITE, url, parts)),
                        "candidates": parts, "selection_field": "url"}
            return super().acquire(result)
        link = _step_url(product)
        if not link:
            return super().acquire(result)
        return self._acquire_model(link, result, url, title=product.get("title") or result.get("title") or "",
                                   sku=product.get("sku"))

    def parse_search(self, content: str) -> list[dict]:
        """Server-rendered BigCommerce Stencil product grid (no JSON-LD here).

        Walks each ``<li class="product">`` block, pulls the ``<a class="card">``
        anchor's ``href`` + ``title`` (real product name) and the
        ``.price--withoutTax`` figure. Relative hrefs are made absolute. Emits
        ``ok:True`` hits carrying title, absolute url, site and price-when-present.
        """
        hits: list[dict] = []
        seen: set[str] = set()
        for block in _LI_SPLIT_RE.split(content or ""):
            if not block.lstrip().lower().startswith("<li"):
                continue
            card = _CARD_RE.search(block)
            if not card:
                continue
            tag = card.group(0)
            href_m = _HREF_RE.search(tag)
            if not href_m:
                continue
            url = urljoin(self.base_url, _strip_tags(href_m.group(1)).replace("&amp;", "&"))

            title_m = _TITLE_ATTR_RE.search(tag)
            title = _strip_tags(title_m.group(1)) if title_m else ""
            if not title:  # fall back to the variant-label card-title div
                ct = _CARD_TITLE_RE.search(block)
                title = _strip_tags(ct.group(1)) if ct else ""
            title = html.unescape(title)
            if not title:
                continue

            # The same page with another filter is another series; "searchid" is not a filter.
            key = url.split("?", 1)[0] + "&".join(re.findall(r"filter_\w+=[^&]*", url))
            if key in seen:
                continue
            seen.add(key)

            sku = re.search(r'\bdata-sku="([^"]+)"', tag)
            group = bool(sku and sku[1].startswith("rd-"))
            hit: dict = {"ok": True, "title": title, "url": url, "site": self.key,
                         "kind": "series" if group else "product", "lists_parts": group,
                         "sku": sku[1] if sku and not group else None,
                         "thumbnail": card_image(block, self.base_url)}
            pm = _PRICE_RE.search(block)
            if pm:
                price = _strip_tags(pm.group(1))
                if price and any(c.isdigit() for c in price):
                    hit.update(_offer(price, title))
            hits.append(hit)
        return hits


ADAPTER = register(ServocityAdapter())

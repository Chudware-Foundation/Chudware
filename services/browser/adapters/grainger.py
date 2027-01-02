"""services/browser/adapters/grainger.py — Grainger source adapter (Parts Library V2).

Commerce/MRO catalog with the richest spec tables of the retail wave: product
pages carry full ``<th>/<td>`` spec grids (milling dia, flutes, coating, ...)
plus datasheet/SDS PDF links. ``acquire`` therefore emits canonical machining
params (:func:`~._retail.normalize_machining_params`) for cutting tools and
downloads the first qualifying datasheet/SDS PDF alongside the record.

Parse strategy: JSON-LD or rendered product cards for search; spec table and
JSON-LD on product pages. Challenges are reported, never solved.
"""
from __future__ import annotations
import re

from ._rendered_cards import first, parse

from . import register
from ._retail import RetailAdapter, priced

SITE = "grainger"
BASE_URL = "https://www.grainger.com"
SEARCH_URL_TMPL = BASE_URL + "/search?searchQuery={query}"
LICENSE_NOTE = (
    "Grainger product data: reference-only, link-out commerce data. This "
    "adapter never stores or redistributes Grainger's page content — only a "
    "small price/spec record copied with provenance (source URL + fetch "
    "timestamp), plus vendor-published datasheet/SDS PDFs fetched under the "
    "user's own session for their own use. See contracts/license_debt.md."
)

_LOGIN_WALL_MARKERS = ('id="signInEmail"', "Create Account to See Your Price")
# "Whoops, we couldn't find that." is Grainger's edge/bot-block page (served with
# HTTP 200 for the homepage and every search URL alike when traffic looks
# non-residential/automated) — confirmed via a live probe 2026-07-07. Without this
# marker the block page silently parses to zero JSON-LD products and reports a
# confusing "no hits parsed" error instead of a clean, expected bot-wall degradation.
_CHALLENGE_MARKERS = ("Access Denied", "Reference #", "Pardon Our Interruption",
                      "Whoops, we couldn't find that", "Whoops, we couldn&#39;t find that")


class GraingerAdapter(RetailAdapter):
    key = SITE
    base_url = BASE_URL
    search_url_tmpl = SEARCH_URL_TMPL
    license_note = LICENSE_NOTE
    login_wall_markers = _LOGIN_WALL_MARKERS
    challenge_markers = _CHALLENGE_MARKERS
    currency = "USD"
    pack_prices = True

    def parse_search(self, content: str) -> list[dict]:
        hits = super().parse_search(content)
        if hits:
            return hits
        root = parse(content)
        for card in root.find_all(lambda n: n.attrs.get("data-testid") == "product-detail-wrapper"):
            link = first(card, lambda n: n.tag == "a" and n.attrs.get("data-testid") == "product-detail-title")
            image = first(card, lambda n: n.tag == "img" and n.attrs.get("data-testid") == "scaled-image")
            if not link or not link.attrs.get("href") or not link.text():
                continue
            text = card.text()
            price = re.search(r"\$\s*([\d,]+(?:\.\d{2})?)", text)
            hit = {"title": link.text(), "url": link.attrs["href"],
                   "sku": image.attrs.get("alt") if image and link.attrs["href"].endswith(
                       "-" + (image.attrs.get("alt") or "?")) else None,
                   "thumbnail": image.attrs.get("src") if image else None, "price": None}
            if price:
                # "$12.34 / pkg of 100" or "/ each": anything else stays a listed price.
                hit.update(priced(price.group(1), text[price.end():price.end() + 80]))
                if hit["price_basis"] == "unknown":
                    hit.update(self._unstated_basis(price.group(1), link.text()))
            hits.append(hit)
        return hits or self._category_page(root)

    def _category_page(self, root) -> list[dict]:
        """A plain word ("end mill") redirects to a category page: product tables, or
        tiles for the categories below it."""
        hits = []
        for group in root.find_all(lambda n: re.fullmatch(r"collection-\d+", n.attrs.get("data-testid") or "")):
            heading = first(group, lambda n: (n.attrs.get("data-testid") or "").startswith("collection-title-"))
            image = first(group, lambda n: n.tag == "img" and n.attrs.get("data-testid") == "scaled-image")
            names = []
            for row in group.find_all(lambda n: n.tag == "tr") if heading else []:
                cells = [cell for cell in row.children if getattr(cell, "tag", "") in ("td", "th")]
                if any(cell.tag == "th" for cell in cells):
                    names = [" ".join(cell.text().split()) for cell in cells]
                    continue
                specs = []
                for i, cell in enumerate(cells):
                    name = names[i] if len(names) == len(cells) else ""
                    link = first(cell, lambda n: n.tag == "a" and (n.attrs.get("href") or "").startswith("/product/"))
                    text = " ".join(cell.text().split())
                    if not link or not link.text():
                        # A dash, or a brand that does not make this size, says nothing.
                        if not first(cell, lambda n: n.tag == "span" and "No product" in n.text()) and (
                                text.strip("\u2014- ") not in ("", "Multiple")):
                            specs.append(f"{name} {text}".strip())
                        continue
                    # One column per brand, each with its own item and price.
                    brand = name if name.isupper() else None
                    hit = {"title": " ".join(filter(None, (brand, heading.text(), link.text()))),
                           "url": link.attrs["href"], "sku": link.text(), "manufacturer": brand,
                           "description": ", ".join(specs),
                           "thumbnail": image.attrs.get("src") if image else None, "price": None}
                    # The cell's tooltip also says what the price buys: "$5.46 / each".
                    # A table without brands has the price in its last column.
                    told = cell.attrs.get("title") or text.removesuffix(link.text())
                    if "$" not in told and brand is None:
                        told = " ".join(cells[-1].text().split())
                    price = re.search(r"\$\s*([\d,]+(?:\.\d{2})?)(.*)", told)
                    if price:
                        hit.update(priced(price.group(1), price.group(2)))
                    hits.append(hit)
        if hits:
            return hits
        for tile in root.find_all(lambda n: n.tag == "a" and re.fullmatch(
                r"branch-item-\d+", n.attrs.get("data-testid") or "")):
            image = first(tile, lambda n: n.tag == "img")
            if tile.attrs.get("title") and tile.attrs.get("href"):
                hits.append({"title": tile.attrs["title"], "url": tile.attrs["href"], "kind": "category",
                             "thumbnail": image.attrs.get("src") if image else None})
        return hits


ADAPTER = register(GraingerAdapter())

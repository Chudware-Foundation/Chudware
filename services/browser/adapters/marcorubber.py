"""services/browser/adapters/marcorubber.py — Marco Rubber source adapter (Parts Library V2).

Marco Rubber (marcorubber.com): O-rings and seals with a material selector.
Product pages carry spec PDFs, so ``acquire`` uses the inherited default
``extract_params`` — :func:`~._retail.find_datasheet_url` grabs the datasheet/
spec PDF. Challenge/login pages degrade to ``login_required`` — never solved.

Searches its shop, ``/store?searchQuery=<q>`` (an Angular page, checked 2027-01-02): one
card per item number with its material, sizes, temperatures and hardness. Prices are shown
only as one to seven dollar signs. The site's other search, ``/search-results``, finds
articles and size charts, not parts. The shop knows a standard size as "214", not "AS568-214".

The public catalog needs no login: the header "Sign In" link rides on every page.
"""
from __future__ import annotations

import re

from . import register
from ._rendered_cards import first, parse, spaced
from ._retail import RetailAdapter
from .parker import _AS568_RE

SITE = "marcorubber"
BASE_URL = "https://www.marcorubber.com"
SEARCH_URL_TMPL = BASE_URL + "/store?searchQuery={query}"
LICENSE_NOTE = (
    "Marco Rubber product data: reference-only, link-out commerce data. This "
    "adapter never stores or redistributes Marco Rubber's page content — only a "
    "small price/spec record copied with provenance (source URL + fetch "
    "timestamp) for the user's own sourcing decision, never LLM-generated. "
    "Datasheets remain the manufacturer's documents fetched for the user's own "
    "engineering reference. See contracts/license_debt.md."
)

# The public catalog needs no login; the header "Sign In" link rides every page
# (no password field), so it is NOT a wall marker here — confirmed false positive.
_LOGIN_WALL_MARKERS: tuple[str, ...] = ()
_CHALLENGE_MARKERS = ("Access Denied", "Pardon Our Interruption")

class MarcoRubberAdapter(RetailAdapter):
    key = SITE
    hosts = ("www.marcorubber.com",)
    result_kinds = ("product",)
    cad_acquisition = False
    login_required = False
    api = False
    base_url = BASE_URL
    search_url_tmpl = SEARCH_URL_TMPL
    license_note = LICENSE_NOTE
    login_wall_markers = _LOGIN_WALL_MARKERS
    challenge_markers = _CHALLENGE_MARKERS

    def search_url(self, query: str) -> str:
        return super().search_url(_AS568_RE.sub(r"\1", query))

    def parse_search(self, content: str) -> list[dict]:
        hits = []
        for card in parse(content).find_all(lambda n: n.has_class("product-results-card")):
            link = first(card, lambda n: n.tag == "a" and (n.attrs.get("href") or "").startswith("/product/"))
            image = first(card, lambda n: n.tag == "img" and n.has_class("product-thumbnail"))
            if not link or not link.text():
                continue
            number = link.text()
            # Each fact follows its label in bold; the two temperatures follow an icon instead.
            facts = {}
            for bold in card.find_all(lambda n: n.tag == "b"):
                facts[bold.text().strip(": ")] = ""
            text, labels = spaced(card), list(facts)
            for label, after in zip(labels, [*labels[1:], None]):
                value = text.partition(label)[2].lstrip(": ")
                facts[label] = (value.partition(f" {after}")[0] if after else value).strip()
            inside, section = (re.match(r"[\d.]+\s?mm", facts.get(name, "")) for name in ("ID", "CS"))
            limits = re.findall(r"-?\d+ \u00b0C", text)
            hardness = re.match(r"\d+", facts.get("Hardness", ""))
            size = re.search(r"-(\d{3})$", number)
            material = facts.get("Material Type") or None
            hits.append({
                "title": f"{number} O-Ring, {material}" if material else f"{number} O-Ring",
                "url": link.attrs["href"], "sku": number, "manufacturer": "Marco Rubber", "material": material,
                "thumbnail": image.attrs.get("src") if image else None,
                "description": ", ".join(filter(None, (
                    f"Size AS568-{size.group(1)}" if size else None,
                    f"ID {inside.group()}" if inside else None, f"CS {section.group()}" if section else None,
                    facts.get("Color"), f"hardness {hardness.group()}" if hardness else None,
                    f"{limits[1]} to {limits[0]}" if len(limits) == 2 else None,
                    facts.get("Properties", "").removesuffix("More").strip(),
                    "In stock" if "In Stock" in text else None)))})
        return hits


ADAPTER = register(MarcoRubberAdapter())

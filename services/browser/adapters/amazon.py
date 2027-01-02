"""services/browser/adapters/amazon.py — Amazon source adapter.

Amazon is COMMERCE, not a CAD source: there is no downloadable file here, only
a structured price/availability record copied from the product page with
provenance (see ``contracts/advisor.md`` §7 / ``contracts/research_tools.md``
§1 — "numbers copied-with-provenance, never generated"). This adapter never
downloads anything and never attempts redistribution of Amazon's content; it
only surfaces a link-out plus the price/availability fields a human would read
off the page themselves. See docs/dev/amazon-sourcing.md.

Amazon bot challenges are reported distinctly and never solved or bypassed.

LIVE SHAPE (verified 2026-07-07 against a real fetched
``https://www.amazon.com/s?k=m3+screw`` page, HTTP 200, no captcha): the search
results page is SERVER-RENDERED. Each result is a ``<div ... data-asin="B0…"
data-component-type="s-search-result">`` card carrying a non-empty 10-char
ASIN. The title lives in ``<a class="a-link-normal s-line-clamp-2 … s-link-style
a-text-normal" href="…"><h2 …><span>TITLE</span></h2></a>``; the price is a
``<span class="a-offscreen">$X.YZ</span>`` inside an ``<span class="a-price">``
block. ``search`` splits the page on card boundaries and parses title/price
WITHIN each card slice (so a priceless card yields ``price=None`` instead of
borrowing the next card's price). The ASIN is the natural SKU and the canonical
product URL is ``https://www.amazon.com/dp/<ASIN>`` (sponsored hrefs are
``/sspa/click?…`` tracking redirects, so we do NOT trust the raw href).

The ``acquire()`` product-page regexes below remain a best-effort shape not yet
live-verified against a real product page.
"""
from __future__ import annotations

import html
import re

from .. import ratelimit, session as _session
from . import fail, is_login_wall, login_required, make_hit, provenance_envelope, quote_query, register
from ._retail import _is_captcha, card_image

SITE = "amazon"
BASE_URL = "https://www.amazon.com"
SEARCH_URL_TMPL = BASE_URL + "/s?k={query}"
LICENSE_NOTE = (
    "Amazon product data: Amazon's Conditions of Use prohibit scraping product "
    "data for redistribution/republication. This adapter is link-out only — it "
    "never stores or redistributes Amazon's page content, only a small "
    "price/availability record copied with provenance (source URL + fetch "
    "timestamp) for the user's own sourcing decision. See "
    "contracts/license_debt.md."
)

# NOTE: 'name="signIn"' is deliberately absent — every ordinary Amazon page
# carries a hidden sign-in nav form with that attribute (live-probe 2026-07-07
# false positive); only markers unique to the actual auth interstitial belong here.
_LOGIN_WALL_MARKERS = ('id="ap_email"', 'Sign in to your account')
# Bot-challenge markers: never bypass.
_CHALLENGE_MARKERS = (
    "Enter the characters you see",
    "/errors/validateCaptcha",
    "Robot Check",
    "Type the characters you see in this image",
)

# Live shape (verified 2026-07-07): each result card is a <div … data-asin="B0…"
# data-component-type="s-search-result">. We locate the card boundaries with this
# marker (it matched all 22 organic+sponsored cards on the real page) and parse
# title/price WITHIN each card slice — never across card boundaries.
_CARD_RE = re.compile(
    r'data-asin="(?P<asin>[A-Z0-9]{10})"[^>]*data-component-type="s-search-result"',
    re.IGNORECASE,
)
# Title: the s-line-clamp title anchor, then <h2 …><span>TITLE</span></h2>.
_TITLE_RE = re.compile(
    r'<a[^>]*class="[^"]*s-line-clamp[^"]*"[^>]*>\s*'
    r'<h2[^>]*>\s*<span[^>]*>(?P<title>[^<]{2,400})</span>',
    re.IGNORECASE | re.DOTALL,
)
# Price: <span class="a-offscreen">$X.YZ</span> — only a bare "$"-leading value,
# so "List: $9.99" strike-through prices are skipped.
_PRICE_RE = re.compile(
    r'<span[^>]*class="[^"]*a-offscreen[^"]*"[^>]*>(?P<price>\$(?:\d{1,3}(?:,\d{3})+|\d{1,9})(?:\.\d{2})?)</span>',
    re.IGNORECASE,
)
_AVAILABILITY_RE = re.compile(
    r'id="availability"[^>]*>\s*<span[^>]*>(?P<availability>[^<]+)</span>', re.IGNORECASE
)
_AGENT_NOTICE = "unauthorized AI agent violates"
_ASIN_RE = re.compile(r'"asin"\s*:\s*"(?P<asin>[A-Z0-9]{10})"', re.IGNORECASE)
_PRIME_RE = re.compile(r'aria-label="Amazon Prime"', re.IGNORECASE)


def _strip_tags(text: str) -> str:
    return html.unescape(re.sub(r"<[^>]+>", "", text)).strip()


def product_asin(query: str) -> str:
    """Take a bare ASIN or an Amazon.com product link. Drop all tracking data."""
    query = query.strip()
    if re.fullmatch(r"[A-Za-z0-9]{10}", query) and any(c.isdigit() for c in query):
        return query.upper()
    match = re.fullmatch(
        r"https://(?:www\.)?amazon\.com/(?:[^/?#]+/)?(?:dp|gp/product|gp/aw/d)/"
        r"([a-z0-9]{10})(?:[/?#].*)?", query, re.I | re.ASCII)
    return match[1].upper() if match else ""


def _fetch(url: str, op: str) -> dict:
    page = _session.browser_fetch(url, SITE)
    if not page.get("ok"):
        failure = {**page, "site": SITE, "op": op, "url": url}
        if (page.get("reason") not in {"blocked", "captcha", "challenge_page", "bot_walled",
                                      "rate_limited", "cooldown_active", "http_403", "http_429"}
                and page.get("status") not in (403, 429, 503)):  # 503 is its robot page
            return failure
        if page.get("status") == 503:
            failure["reason"] = "blocked"
    else:
        content = page.get("content", "")
        captcha = _is_captcha(page.get("final_url") or url, content)
        if captcha or is_login_wall(content, _CHALLENGE_MARKERS):
            failure = fail(SITE, op, "captcha" if captcha else "blocked", url=url)
        elif _AGENT_NOTICE in content:
            # Its answer to software it takes for an AI agent. Ask no more today, and never press "Continue".
            ratelimit.note_result(SITE, 403, retry_after_s=86400)
            failure = fail(SITE, op, "policy_refused", url=url)
        elif is_login_wall(content, _LOGIN_WALL_MARKERS):
            return {**login_required(SITE, url), "site": SITE, "op": op, "url": url}
        else:
            return page
    # Do not retry a challenge or open a browser without an explicit choice.
    refused = "Amazon's Conditions of Use do not allow this search by software. " if (
        failure["reason"] == "policy_refused") else ""
    failure["hint"] = f"{refused}Review {url} in your browser. Share the selected ASIN, price and delivery date."
    failure["ask_user"] = {
        "id": "amazon.review_offer", "kind": "approval", "required": True, "suggested": False,
        "prompt": "Review this Amazon listing in your browser?",
        "why": "Amazon requires manual review before the offer can be checked.",
        "proposal": f"Open {url} and check the seller, pack size, ship-from location and delivery date.",
    }
    return failure


_PRODUCT_TITLE = re.compile(r'<span\b[^>]*\bid="productTitle"[^>]*>(.*?)</span>', re.I | re.S)
_SELECTED = re.compile(r'<input\b(?=[^>]*\bid="ASIN")(?=[^>]*\bvalue="([A-Z0-9]{10})")[^>]*>', re.I)
_PAY_PRICE = re.compile(r'<span\b[^>]*class="[^"]*\bpriceToPay\b[^"]*"[^>]*>\s*', re.I)


# Accept only an explicit country in the selected listing, never a seller name,
# delivery destination, Prime badge or the item's country of manufacture.
_SHIP_COUNTRY = re.compile(r'<(?:span|div)\b[^>]*\sid="shipFromCountry"[^>]*>\s*([^<]{2,60})<', re.I)
_COUNTRIES = {"us": "US", "usa": "US", "united states": "US", "united states of america": "US",
              "ca": "CA", "canada": "CA", "mx": "MX", "mexico": "MX", "cn": "CN", "china": "CN"}


class AmazonAdapter:
    key = SITE

    def search(self, query: str) -> list[dict]:
        asin = product_asin(query)
        if asin:
            url = BASE_URL + "/dp/" + asin
            detail = self.acquire({"url": url, "asin": asin})
            if not detail.get("ok"):
                return [{**detail, "op": "search"}]
            if not detail.get("title"):
                return [fail(SITE, "search", "parse_failed", "Check the product title in your browser.", url=url)]
            price = detail.get("price")
            return [make_hit(SITE, title=detail["title"], url=url, sku=asin,
                             price=float(price[1:].replace(",", "")) if price else None,
                             currency=detail["currency"], stock=detail.get("stock"),
                             extra={"asin": asin, "fetched_ts": detail["fetched_ts"], "offer_url": url,
                                    "ship_from_country": detail.get("ship_from_country"),
                                    "ship_from_source": detail.get("ship_from_source")})]
        if "://" in query:
            return [fail(SITE, "search", "bad_result", "Paste an Amazon.com product link or ASIN.")]
        url = SEARCH_URL_TMPL.format(query=quote_query(query))
        result = _fetch(url, "search")
        if not result.get("ok"):
            return [result]
        content = result.get("content", "")
        # Split the page on card boundaries and parse each card slice in
        # isolation so title/price never leak across cards.
        cards = list(_CARD_RE.finditer(content))
        hits = []
        for idx, m in enumerate(cards):
            asin = m.group("asin")
            if not asin:
                continue  # skip cards with an empty ASIN
            start = m.start()
            end = cards[idx + 1].start() if idx + 1 < len(cards) else len(content)
            block = content[start:end]
            title_match = _TITLE_RE.search(block)
            if not title_match:
                continue  # no readable title → not a real product card
            price_match = _PRICE_RE.search(block)
            hits.append(make_hit(
                SITE, title=_strip_tags(title_match.group("title")),
                url=BASE_URL + "/dp/" + asin, sku=asin,
                price=float(price_match.group("price")[1:].replace(",", "")) if price_match else None,
                currency="USD" if price_match else None,
                thumbnail=card_image(block, result.get("final_url") or url),
                extra={"asin": asin, "fetched_ts": result.get("fetched_ts")},
            ))
        if not hits and not re.search(r"\bno results for\b", content, re.I):
            return [fail(SITE, "search", "parse_failed", "No recognizable results on the page.", url=url)]
        return hits

    def acquire(self, result: dict) -> dict:
        url = result.get("url", "")
        if not url:
            return fail(SITE, "acquire", "bad_result", "result has no 'url'")

        asin = product_asin(url)
        if not asin:
            return fail(SITE, "acquire", "bad_result", "Choose an Amazon.com product link.")
        url = BASE_URL + "/dp/" + asin
        page = _fetch(url, "acquire")
        if not page.get("ok"):
            return page
        content = page.get("content", "")
        # Recommendations may carry unrelated ASINs and prices. Prefer the selected variant.
        selected = _SELECTED.search(content)
        identities = {selected[1].upper()} if selected else {x.upper() for x in _ASIN_RE.findall(content)}
        requested = str(result.get("asin") or result.get("sku") or asin).upper()
        if (requested != asin or identities != {asin}
                or product_asin(page.get("final_url") or url) != asin):
            return fail(SITE, "acquire", "unsupported",
                        "Verify the selected ASIN and variant on the Amazon product page.", url=url)
        title = _PRODUCT_TITLE.search(content)
        prices = {m["price"] for marker in _PAY_PRICE.finditer(content)
                  if (m := _PRICE_RE.match(content, marker.end()))}
        if not title and not selected:
            prices = set(_PRICE_RE.findall(content))
        availability_match = _AVAILABILITY_RE.search(content)
        availability = _strip_tags(availability_match["availability"]) if availability_match else None
        unavailable = bool(re.search(r"\b(out of stock|currently unavailable)\b", availability or "", re.I))

        origins = _SHIP_COUNTRY.findall(content)
        country = _COUNTRIES.get(origins[0].strip().casefold()) if selected and len(origins) == 1 else None
        return provenance_envelope(
            ship_from_country=country,
            ship_from_source=url if country else None,
            source_url=url,
            session_profile_used=page.get("session_profile_used", SITE),
            license_note=LICENSE_NOTE,
            artifact_path=None,
            fetched_ts=page.get("fetched_ts"),
            title=_strip_tags(title[1]) if title else None,
            price=next(iter(prices)) if len(prices) == 1 and not unavailable else None,
            availability=availability,
            stock=0 if unavailable else None,
            asin=asin,
            prime=bool(_PRIME_RE.search(content)),
            currency="USD",
        )


ADAPTER = register(AmazonAdapter())

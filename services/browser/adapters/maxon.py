"""maxon search and product-page CAD/datasheet acquisition.

The site's own search finds articles, not products (seen 2027-01-02), so a search opens
the US shop's list for the kind of product asked for and picks its filters from the sizes
in the query. Downloads remain subject to the vendor's terms.
"""
from __future__ import annotations

import html
import json
import re
import zipfile
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import quote, unquote, urlsplit

from services.browser.cad_validate import classify_artifact, extract_cad, validate_cad
from services.browser.challenge import classify_challenge

from .. import session as _session
from . import (abs_url, download_path, fail, is_login_wall, login_required, make_hit,
               own_address, provenance_envelope, register, source_failure)
from ._rendered_cards import first, parse
from ._retail import _price

SITE = "maxon"
BASE_URL = "https://www.maxongroup.com"
LICENSE_NOTE = (
    "maxon CAD models and datasheets are fetched under the user's own "
    "authenticated maxon session for their own engineering use and are not "
    "redistributed. This adapter downloads only under the user's own "
    "authenticated maxon session. See contracts/license_debt.md."
)
_LOGIN_WALL_MARKERS = ('Log in to maxon', 'id="loginForm"', 'class="login-form"',
                       'Please sign in to download')
_ANCHOR_RE = re.compile(
    r'<a\b[^>]*\bhref\s*=\s*(["\'])(?P<href>.*?)\1[^>]*>(?P<text>.*?)</a\s*>',
    re.IGNORECASE | re.DOTALL)
_CAD_EXTENSIONS = {"step", "stp", "iges", "igs", "stl", "obj", "3mf", "zip", "rar"}
# Even unsupported native files count when deciding whether an archive is ambiguous.
_CAD_MEMBERS = {".step", ".stp", ".iges", ".igs", ".stl", ".obj", ".3mf",
                ".sldprt", ".sldasm", ".catpart", ".catproduct", ".ipt", ".iam",
                ".prt", ".asm", ".sat", ".x_t", ".dwg", ".dxf", ".fcstd", ".zip", ".rar", ".7z"}
_ALIASES = {"stp": "step", "igs": "iges"}


def _strip_tags(text: str) -> str:
    return html.unescape(re.sub(r"<[^>]+>", "", text or "")).strip()


class _CardFragments(HTMLParser):
    """Keep image/title/price association within each actual search card."""

    _VOID = frozenset({"area", "base", "br", "col", "embed", "hr", "img", "input",
                       "link", "meta", "param", "source", "track", "wbr"})

    def __init__(self):
        super().__init__(convert_charrefs=False)
        self.cards: list[str] = []
        self._depth = 0
        self._parts: list[str] = []

    def handle_starttag(self, tag, attrs):
        if not self._depth:
            classes = dict(attrs).get("class") or ""
            if tag not in {"li", "article", "div"} or not re.search(
                    r"(?:^|\s)(?:product-item|product-card|search-result)(?:\s|$)", classes, re.I):
                return
            self._depth = 1
            self._parts = [self.get_starttag_text()]
        else:
            self._parts.append(self.get_starttag_text())
            if tag not in self._VOID:
                self._depth += 1

    def handle_startendtag(self, tag, attrs):
        if self._depth:
            self._parts.append(self.get_starttag_text())

    def handle_endtag(self, tag):
        if self._depth and tag not in self._VOID:
            self._parts.append(f"</{tag}>")
            self._depth -= 1
            if not self._depth:
                self.cards.append("".join(self._parts))

    def handle_data(self, data):
        if self._depth:
            self._parts.append(data)

    def handle_entityref(self, name):
        if self._depth:
            self._parts.append(f"&{name};")

    def handle_charref(self, name):
        if self._depth:
            self._parts.append(f"&#{name};")


def _card_fragments(content: str) -> list[str]:
    parser = _CardFragments()
    parser.feed(content)
    return parser.cards


class MotorAdapter:
    """Product-specific download handling shared by the three motor vendors."""

    key: str
    license_note: str
    login_markers: tuple[str, ...]

    def _page_failure(self, op: str, url: str, content: str, *, check_login: bool = True) -> dict | None:
        challenge = classify_challenge(content, url)
        if challenge == "captcha" or "recaptcha verification failed" in content.lower():
            return fail(self.key, op, "captcha", "The vendor presented a captcha challenge.", url=url)
        if re.search(r"\b(?:access denied|request blocked|automated access denied)\b", content, re.I):
            return fail(self.key, op, "blocked", "The vendor blocked the request.", url=url)
        if challenge == "2fa" or (check_login and is_login_wall(content, self.login_markers)):
            question = login_required(self.key, url)
            return fail(self.key, op, "login_required", question["hint"], url=url,
                        ask_user=question.get("ask_user"))
        return None

    def acquire(self, result: dict) -> dict:
        url = abs_url("", result.get("url"))
        if not url:
            return fail(self.key, "acquire", "not_found", "The result has no valid product URL.")
        if result.get("kind") not in (None, "product", "model"):
            return fail(self.key, "acquire", "unsupported",
                        "Select a specific product/configuration before downloading.", url=url)
        requested = result.get("requested_format") or result.get("format") or ""
        if not isinstance(requested, str):
            return fail(self.key, "acquire", "unsupported", "Invalid requested format.", url=url)
        requested = _ALIASES.get(requested.lower().lstrip("."), requested.lower().lstrip("."))
        if requested and requested not in {"step", "iges", "stl", "obj", "3mf", "zip", "pdf"}:
            return fail(self.key, "acquire", "unsupported", "The requested format is not supported.", url=url)

        page = _session.browser_fetch(url, self.key)
        if not page.get("ok"):
            return source_failure(self.key, "acquire", page, url=url)
        content = page.get("content") or ""
        page_url = page.get("final_url") or url
        wall = self._page_failure("acquire", page_url, content)
        if wall:
            return wall

        links = []
        seen = set()
        for match in _ANCHOR_RE.finditer(content):
            link = abs_url(page_url, html.unescape(match.group("href")))
            if not link or link in seen:
                continue
            ext = Path(urlsplit(link).path).suffix.lower().lstrip(".")
            if ext in _CAD_EXTENSIONS or ext == "pdf":
                links.append((link, ext, _strip_tags(match.group("text"))))
                seen.add(link)
        cad = [item for item in links if item[1] in _CAD_EXTENSIONS]
        documents = [item for item in links if item[1] == "pdf"]
        selected_url = result.get("cad_url") or result.get("download_url")
        if requested == "pdf" or (not requested and not cad):
            candidates = documents
            # Prefer actual data/catalog sheets over unrelated manuals/forms.
            sheets = [item for item in candidates if re.search(
                r"data.?sheet|spec(?:ification)?|catalog", item[0] + " " + item[2], re.I)]
            if sheets and not selected_url:
                candidates = sheets
        else:
            candidates = cad
            if requested:
                candidates = [item for item in cad if _ALIASES.get(item[1], item[1]) == requested
                              or (item[1] in {"zip", "rar"} and requested not in {"pdf", "zip"})]
        if selected_url:
            selected_url = abs_url(page_url, selected_url)
            candidates = [item for item in candidates if item[0] == selected_url]
        if len(candidates) > 1:
            identity = str(result.get("sku") or result.get("mpn") or "").strip()
            if identity:
                identity_re = re.compile(r"(?<![A-Za-z0-9_-])" + re.escape(identity) +
                                         r"(?![A-Za-z0-9_-])", re.I)
                exact = [item for item in candidates if identity_re.search(item[0] + " " + item[2])]
                if len(exact) == 1:
                    candidates = exact
        if not candidates:
            return fail(self.key, "acquire", "not_found", "No matching download link was found.", url=page_url)
        if len(candidates) != 1:
            return fail(self.key, "acquire", "unsupported",
                        "Several downloads are available; select the exact product and download URL.", url=page_url)
        download_url, ext, _ = candidates[0]
        if ext == "rar":
            return fail(self.key, "acquire", "unsupported",
                        "This vendor supplies a RAR archive, which cannot be inspected for CAD here.",
                        url=download_url)
        dest, refusal = download_path(self.key, download_url, default="download." + ext)
        if refusal is not None:
            return source_failure(self.key, "acquire", refusal, url=download_url)
        outcome = _session.browser_download(download_url, self.key, dest)
        if not outcome.get("ok"):
            return source_failure(self.key, "acquire", outcome, url=download_url)
        path = outcome.get("dest") or str(dest)
        details: dict = {}
        if ext == "pdf":
            checked = classify_artifact(path, kind="document")
            if not checked.get("ok"):
                return fail(self.key, "acquire", "parse_failed", checked.get("reason", "Invalid PDF."), url=download_url)
            kind, fmt = "document", "pdf"
        else:
            wanted = requested if requested not in {"", "zip"} else None
            checked = validate_cad(path, requested_format=wanted)
            ambiguous_archive = ext == "zip" and bool(checked.get("candidates"))
            if (not checked.get("ok") and not ambiguous_archive) or (
                    wanted and not ambiguous_archive and checked.get("format") != wanted):
                return fail(self.key, "acquire", "parse_failed",
                            checked.get("reason") or "The requested CAD format was not found.", url=download_url)
            if ambiguous_archive and wanted:
                return fail(self.key, "acquire", "unsupported",
                            "The archive has multiple CAD models; select a configuration.", url=download_url)
            kind, fmt = ("archive", "zip") if ambiguous_archive else ("cad", checked["format"])
            if ext == "zip":
                # validate_cad has already bounded and checked every archive member's path.
                try:
                    with zipfile.ZipFile(path) as archive:
                        members = [entry for entry in archive.infolist() if not entry.is_dir()
                                   and Path(entry.filename).suffix.lower() in _CAD_MEMBERS]
                except (OSError, zipfile.BadZipFile) as exc:
                    return fail(self.key, "acquire", "parse_failed", str(exc), url=download_url)
                if requested == "zip" or len(members) != 1:
                    kind, fmt = "archive", "zip"
                    if len(members) != 1:
                        details["archive_note"] = "Multiple CAD files; select the correct configuration manually."
                else:
                    extracted = extract_cad(path, requested_format=wanted)
                    if not extracted.get("ok"):
                        return fail(self.key, "acquire", "parse_failed", extracted.get("reason", "Invalid CAD."),
                                    url=download_url)
                    details["archive_path"] = path
                    details["archive_member"] = extracted.get("member")
                    path = extracted["artifact_path"]
                    fmt = extracted["format"]
        return provenance_envelope(
            source_url=url, session_profile_used=outcome.get("session_profile_used", self.key),
            license_note=self.license_note, artifact_path=str(path), artifact_kind=kind, format=fmt,
            title=result.get("title", ""), sku=result.get("sku"), mpn=result.get("mpn"),
            manufacturer=result.get("manufacturer"), **details)


# What the query calls for → the shop's section for it. Motors otherwise.
_SECTIONS = (("compactdrive", r"compact drive|\bidx"), ("gear", r"gear|\bgp[xs]?\b|\bgpx"),
             ("sensor", r"encoder|sensor|\benx|resolver"),
             ("controller", r"controller|\bepos|\bescon|servo drive|amplifier|\bdriver\b"),
             ("accessories", r"accessor|cable|\bbrake|connector"))
# The unit after a number → the filter it belongs to.
_UNITS = {"mm": "CC_OuterDiameterRanged__c", "w": "CC_TypePowerRanged__c", "v": "CC_NominalVoltageRanged__c"}


# Presses the list's own "Load more" a few times.
_MORE_JS = r"""(function(){var t0=Date.now(),seen=0,pressed=0,since=Date.now();
(function tick(){
 var n=document.querySelectorAll('tr a[href*="/shop/product/"]').length,
  b=document.querySelector('button[class*="loadMore"]');
 if(n!==seen){seen=n;since=Date.now();}
 var quiet=Date.now()-since>700,over=Date.now()-t0>12000;
 if(seen&&quiet&&b&&pressed<4&&!over){pressed++;since=Date.now()+2000;b.click();}
 else if(seen&&quiet||over){var d=document.createElement('div');d.id='__aicad_capture';d.hidden=true;
  d.setAttribute('data-status',seen?'ok':'empty');document.documentElement.appendChild(d);return;}
 setTimeout(tick,150);})();})();"""


def _tokens(text: str) -> set[str]:
    """Words and numbers apart, so "DCX22" matches "DCX 22"."""
    return set(re.findall(r"[a-z]+|\d+(?:\.\d+)?", text.lower()))


def _list_url(query: str) -> str:
    section = next((name for name, words in _SECTIONS if re.search(words, query, re.I)), "motor")
    return f"{BASE_URL}/en-us/shop/products/{section}"


def _filters(content: str, query: str) -> dict:
    """The filter boxes on the page that the query asks for: ``{field: {value: True}}``."""
    options: dict[str, list[str]] = {}
    for box in parse(content).find_all(lambda n: n.tag == "input" and n.attrs.get("type") == "checkbox"):
        if box.attrs.get("name") and box.attrs.get("value"):
            options.setdefault(box.attrs["name"], []).append(box.attrs["value"])
    chosen, words = {}, _tokens(query)
    # "ECX SPEED range" before "EC range": the program with the most words the query has.
    programs = [(len(names), value) for value in options.get("CC_ProductProgram__c", [])
                if (names := _tokens(value) - {"range"}) and names <= words]
    if programs:
        chosen["CC_ProductProgram__c"] = {max(programs)[1]: True}
    sizes = re.findall(r"(\d+(?:\.\d+)?)\s*(mm|w|v)\b", query.lower())
    # A program's name carries its diameter: "DCX 22".
    if programs and not any(unit == "mm" for _, unit in sizes):
        sizes += [(number, "mm") for number in re.findall(r"[a-z]\s?(\d+)(?!\d|\s*[wv]\b)", query.lower())[:1]]
    for number, unit in sizes:
        for value in options.get(_UNITS[unit], []):
            low, _, high = value.partition(" - ")
            if high and float(low) < float(number) <= float(high):
                chosen[_UNITS[unit]] = {value: True}
    return chosen


def _spaced(node) -> str:
    parts = [child if isinstance(child, str) else _spaced(child) for child in node.children]
    return " ".join(" ".join(parts).split())


def _rows(content: str, page_url: str) -> list[dict]:
    hits = []
    for row in parse(content).find_all(lambda n: n.tag == "tr"):
        link = first(row, lambda n: n.tag == "a" and "/shop/product/" in n.attrs.get("href", ""))
        name = first(row, lambda n: n.tag == "h3")
        if not link or not name:
            continue
        sku = unquote(urlsplit(link.attrs["href"]).path.rsplit("/", 1)[-1])
        image = first(row, lambda n: n.tag == "img")
        about = first(row, lambda n: n.tag == "div" and "productInfo" in n.attrs.get("class", "").split("__")[-1:])
        note = about.text().removeprefix(name.text()).strip() if about else ""
        # Each further cell holds a name and a value: "Diameter", "16 mm".
        facts = [_spaced(cell) for cell in row.children if getattr(cell, "tag", "") == "td"]
        cost = re.search(r"Price per item\s*\$\s*([\d,.]+)", _spaced(row))
        price = _price(cost.group(1)) if cost else None
        facts = [fact for fact in facts if fact and "Price per item" not in fact and not fact.endswith("-")]
        hits.append(make_hit(
            SITE, title=f"{name.text()} ({sku})", url=abs_url(page_url, link.attrs["href"]), sku=sku, mpn=sku,
            manufacturer="maxon", price=price, currency="USD" if price is not None else None,
            thumbnail=image.attrs.get("src") if image else None,
            extra={"description": ", ".join(filter(None, (note, *facts)))}))
    return hits


class MaxonAdapter(MotorAdapter):
    key = SITE
    hosts = ("maxongroup.com", "maxongroup.us")
    license_note = LICENSE_NOTE
    login_markers = _LOGIN_WALL_MARKERS

    def search(self, query: str) -> list[dict]:
        url = own_address(query, "maxongroup.com") or _list_url(query)
        found = self._list(url)
        if isinstance(found, dict):
            return [found]
        hits, content = found
        # The page names its own filters; the sizes in the query choose among them.
        chosen = _filters(content, query) if "fields=" not in url else {}
        if chosen:
            fields = quote(quote(json.dumps(chosen, separators=(",", ":")), safe=""), safe="")
            narrowed = self._list(f"{url}?fields={fields}", more=True)
            if isinstance(narrowed, tuple) and narrowed[0]:
                hits = narrowed[0]
        # Listed from the lowest price; put those that share most words with the query first.
        words = _tokens(query)
        return sorted(hits, key=lambda hit: -len(words & _tokens(f"{hit['title']} {hit['sku']} {hit['description']}")))

    def _list(self, url: str, *, more: bool = False) -> tuple[list[dict], str] | dict:
        """``(hits, content)`` of a shop page, with ``more`` than its first 24 rows, or its failure."""
        result = _session.browser_interact(
            url, SITE, _MORE_JS, settle=0.3, timeout=14.0, cache_key=f"{url}#more",
            cacheable=lambda page: 'data-status="ok"' in page) if more else _session.browser_fetch(url, SITE)
        if not result.get("ok"):
            return source_failure(SITE, "search", result, url=url)
        content, page_url = result.get("content") or "", result.get("final_url") or url
        hits = _rows(content, page_url)
        if not hits:
            wall = self._page_failure("search", page_url, content)
            if wall:
                return wall
            if not re.search(r"\b0 of 0 products|no products", content, re.I):
                return fail(SITE, "search", "parse_failed", "The shop page shows no product list.", url=url)
        return hits, content


ADAPTER = register(MaxonAdapter())

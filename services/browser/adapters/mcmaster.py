"""services/browser/adapters/mcmaster.py — McMaster-Carr source adapter.

McMaster-Carr is the canonical MRO/hardware catalog: unlike the commerce-only
Amazon adapter, McMaster has real per-SKU CAD downloads (STEP) behind the
user's own authenticated session, plus a per-download terms click-through on
some catalog pages (same shape as TraceParts — see traceparts.py). This
adapter never accepts those terms on the user's behalf; it detects the
click-through and surfaces :func:`terms_confirmation_required` instead.

``search`` types the query into McMaster's own search box (live-verified 2027-01-02).
The box turns a size in the query into catalog filters ("M8 x 1.25 mm socket head
screw 25 mm long" opens ``/products/socket-head-screws/thread-size~m8-2/length~25-mm/
thread-pitch~1-25-mm/``); a ``/{query}/`` address does not, and answers 404 to a
decimal point. The page it opens shows one of:

* a table with a row per part number (``kind="product"``), with its sizes and price;
* tiles for product families, ``<a class="_selectable_<hash>" href="<slug>~~/">``
  (``kind="series"``). Their links are relative to the page, so they keep its filters.
  When the query named a size, the best fitting family is opened as well for its rows;
* tiles for catalog sections, ``href="<slug>~/"`` (``kind="category"``). The best
  fitting one is opened as well.

The page fills in late, and McMaster answers its own requests with "try again" when
they come quickly, so the page script waits for one of these instead of a fixed time.
A family or section address is also accepted as the query, to list what it holds.

``acquire`` searches for the part number, which opens its row with a "CAD" menu, and
picks "3-D STEP" there; the page then shows the file's address. Signed out, that
address answers 403 to the page itself too, so the file needs the user's own McMaster
login. McMaster also lets a signed-out visitor see only so many pages, then asks to
"log in to continue browsing". Both are reported as ``login_required``. A family
requires the caller to choose a part number before any model is downloaded.
"""
from __future__ import annotations

import html
import json
import re
import urllib.parse

from .. import challenge, session as _session
from ..cad_validate import validate_cad
from . import (download_path, fail, is_login_wall, login_required, make_hit,
               own_address, provenance_envelope, quote_query, register, source_failure,
               terms_confirmation_required)
from ._rendered_cards import first, parse
from ._retail import priced

SITE = "mcmaster"
BASE_URL = "https://www.mcmaster.com"
#: For a person to open. It ignores sizes, so Chudware itself uses the search box.
SEARCH_URL_TMPL = BASE_URL + "/{query}/"
LICENSE_NOTE = (
    "McMaster-Carr CAD models are provided for the customer's own use in "
    "designing/manufacturing products they purchase McMaster parts for, under "
    "a session-scoped license tied to the user's own McMaster account — not a "
    "general redistribution license. This adapter downloads a SKU's CAD only "
    "under the user's own authenticated session. See contracts/license_debt.md."
)

_LOGIN_WALL_MARKERS = ('id="SignInEmail"', 'class="sign-in-form"')
_TERMS_MARKERS = ('Accept the terms', 'class="cad-terms"', 'License agreement required')
_TERMS_SUMMARY = (
    "McMaster gates this SKU's CAD download behind a licence/terms click-through; "
    "this adapter never accepts those terms on your behalf"
)
# "_partNumberLink_<hash>", and "_selectedPartNumberLink…" on the one part a search leaves.
_PART_LINK = "artNumberLink"
# A concrete McMaster SKU part number, e.g. 90044A203 / 91290A115.
_PART_NUMBER_RE = re.compile(r'\b(\d{3,6}[A-Z]\d{2,5})\b')


def _words(node) -> str:
    """Cell text as written. ``Node.text`` strips each piece, which turns 2 1/2 into 21/2."""
    def pieces(item):
        if isinstance(item, str):
            return item
        text = "".join(map(pieces, item.children))
        return f" {text} " if item.tag in ("br", "div") else text
    return " ".join(pieces(node).split())


def _spec(name: str, value: str) -> str:
    """One readable size: ("Head, mm Dia.", "13") → "13 mm Head Dia."."""
    unit = re.search(r", (mm|in\.|ft\.|m|psi|lbs?\.|rpm|° [CF]|gpm|V|W|A|°)(?= |$)", name)
    if unit:
        name = name[:unit.start()] + name[unit.end():]
    return f"{value} {unit.group(1)} {name}" if unit else f"{value} {name}"


def _product_rows(content: str, page_url: str) -> list[dict]:
    """A hit for every part number in the page's tables."""
    if _PART_LINK not in content:
        return []
    hits, seen = [], set()
    heading, image, groups, columns, pivots = "", None, [], [], {}
    for node in parse(content).find_all(lambda n: n.tag in ("h2", "img", "tr")):
        if node.tag == "h2":
            heading, image, columns, pivots = _words(node), None, [], {}
            continue
        if node.tag == "img":
            source = (node.attrs.get("srcset") or node.attrs.get("src") or "").split(" ")[0]
            image = image or (source if heading and "/ImageCache/" in source else None)
            continue
        cells = [cell for cell in node.children if getattr(cell, "tag", "") in ("td", "th")]
        if any(cell.tag == "th" for cell in cells):
            # Two header rows: groups spanning columns ("Head"), then the columns ("Dia.").
            names = [_words(cell) for cell in cells for _ in range(_span(cell))]
            groups, columns = columns if len(columns) == len(names) else [""] * len(names), names
            continue
        links = {i: link for i, cell in enumerate(cells)
                 if (link := first(cell, lambda n: n.tag == "a"
                                   and _PART_LINK in n.attrs.get("class", "")))}
        if not links:
            # A full-width row names what the rows under it share: the material, the thread.
            if cells and _span(cells[0]) > 1 and (text := _words(cells[0])):
                pivots = {width: t for width, t in pivots.items() if width > _span(cells[0])}
                pivots[_span(cells[0])] = text
            continue
        # The header has one cell more than the body, in front.
        names = ([""] * len(cells) + columns)[-len(cells):]
        over = ([""] * len(cells) + groups)[-len(cells):]
        at = min(links)
        specs = [_spec(f"{over[i]} {names[i]}".strip(), text) for i, cell in enumerate(cells[:at])
                 if (text := _words(cell)).strip("\u2014") and names[i]
                 and not names[i].startswith("Pkg.")]
        title = ", ".join(part for part in (heading, *pivots.values(), *specs[:1]) if part)
        for i, link in links.items():
            sku = _words(link)
            # Columns past the first part number are other packs of it, or the tools for it.
            if not sku or sku in seen or (over[i] != over[at] and "Pack" not in over[i]):
                continue
            seen.add(sku)
            listed = _words(cells[i + 1]).lstrip("$") if i + 1 < len(cells) else ""
            sold = names[i + 1] if i + 1 < len(names) else ""
            # "1-4" heads the price for a small quantity.
            single = sold == "Each" or bool(re.fullmatch(r"1-\d+", sold))
            packed = i and names[i - 1].startswith("Pkg.") and (single or sold == "Pkg.")
            basis = f"per pack of {_words(cells[i - 1])}" if packed else "each" if single else ""
            offer = priced(listed, basis)
            hits.append(make_hit(
                SITE, title=f"{title} ({sku})", url=f"{BASE_URL}/{sku}/",
                sku=sku, price=offer.pop("price"), currency="USD" if offer else None, thumbnail=image,
                extra={"description": ", ".join(specs), **offer}))
    return hits


def _span(cell) -> int:
    value = cell.attrs.get("colspan") or ""
    return int(value) if value.isdigit() else 1


def _tiles(content: str) -> list[dict]:
    """Product families, then catalog sections, that the page script listed."""
    sentinel = first(parse(content), lambda n: n.attrs.get("id") == "__aicad_capture")
    hits = [make_hit(SITE, title=link.attrs["title"], url=link.attrs["href"], kind=link.attrs["data-kind"],
                     thumbnail=link.attrs.get("data-image"), extra={"lists_parts": True})
            for link in sentinel.find_all(lambda n: n.tag == "a")] if sentinel else []
    return sorted(hits, key=lambda hit: hit["kind"] != "series")


def _part_number_from_url(url: str) -> str:
    """A McMaster product URL is keyed by the SKU: ``/90044A203/`` → ``90044A203``.
    Returns "" for family/category/search URLs (which carry no single SKU)."""
    for seg in reversed(urllib.parse.urlparse(url).path.strip("/").split("/")):
        m = _PART_NUMBER_RE.fullmatch(seg)
        if m:
            return m.group(1)
    return ""


# Types the query into the search box (or, with none, reads the page it is on) and waits
# for part numbers, tiles or "No results". A search goes on into the section that fits the
# query best and, once it has become filters (a size was chosen), into the first family.
# The tiles passed on the way are listed in the sentinel, with full addresses.
_CATALOG_JS = r"""(function(q,part,cad){
var t0=Date.now(),start=location.href,sent=q?0:1,listed={},from='',seen=-1,since=0,picked=0,file='';
var words=q.toLowerCase().split(/[^a-z0-9]+/);
function all(s){return [].slice.call(document.querySelectorAll(s));}
function pub(s){var d=document.createElement('div');d.id='__aicad_capture';d.hidden=true;
 d.setAttribute('data-status',s);d.setAttribute('data-url',location.href);d.setAttribute('data-file',file);
 Object.keys(listed).forEach(function(u){d.appendChild(listed[u]);});
 document.documentElement.appendChild(d);}
function tile(a){var i=a.querySelector('img[alt]'),href=(a.getAttribute('href')||'').split('?')[0];
 if(!i||!i.alt||!/~\/$/.test(href))return null;
 var u=new URL(href,location.href).href,o=document.createElement('a');o.href=u;o.title=i.alt;
 o.setAttribute('data-kind',/~~\/$/.test(href)?'series':'category');
 var src=(i.getAttribute('srcset')||i.getAttribute('src')||'').split(' ')[0];if(src)o.setAttribute('data-image',src);
 // The last word of a query names the thing: "aluminum tube" is a tube.
 var t=i.alt.toLowerCase().split(/[^a-z0-9]+/),fit=-1;
 words.forEach(function(w,n){if(w.length>2&&t.some(function(x){return x.slice(0,3)===w.slice(0,3);}))fit=n;});
 return {a:a,out:o,url:u,family:/~~\/$/.test(href),fit:/assortment/i.test(i.alt)?-2:fit};}
function best(tiles){return tiles.reduce(function(x,y){return !x||y.fit>x.fit?y:x;},null);}
function step(){
 if(/to continue browsing, please log in/i.test(document.body.innerText))return 'login';
 var none=document.querySelector('.nosrchrslts');none=none&&/no results/i.test(none.textContent);
 // The box does nothing until the page's own script is listening, so ask again.
 if(q&&location.href===start&&!none&&Date.now()-sent>3000){
  var i=document.getElementById('SrchEntryWebPart_InpBox'),form=document.getElementById('SrchEntryWebPart_Form'),
   b=form&&form.querySelector('input[type=submit]');
  if(i&&b){if(!sent)form.addEventListener('submit',function(e){e.preventDefault();});
   Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,'value').set.call(i,q);
   i.dispatchEvent(new Event('input',{bubbles:true}));b.click();sent=Date.now();}
  return;}
 if(none)return 'none';
 if(location.href===from||q&&location.href===start)return;
 if(part){
  // The search opens the part's row, with its price and its CAD files, in the table.
  if(!all('[class*="selectedPartNumberLink"]').some(function(a){return a.textContent===q;}))return;
  if(!cad)return 'ok';
  var menu=document.querySelector('[aria-label="Select CAD file type"]');
  if(!menu){since=since||Date.now();return Date.now()-since>5000?'nofile':undefined;}
  if(!picked){if(menu.getAttribute('aria-expanded')!=='true'){menu.click();return;}
   var types=all('[role=option]'),want=['3-D STEP','3-D STEP AP203','3-D IGES'].map(function(w){
    return types.filter(function(o){return o.textContent.trim()===w;})[0];}).filter(Boolean)[0];
   if(!types.length)return;
   if(!want)return 'nofile';
   want.click();picked=1;return;}
  var link=document.querySelector('a[download][href*="/CAD"]');
  if(link){file=link.getAttribute('href');return 'ok';}
  return;}
 var rows=all('[class*="artNumberLink"]').length,
  tiles=rows?[]:all('a[class*="_selectable_"]').map(tile).filter(Boolean);
 if(rows+tiles.length!==seen){seen=rows+tiles.length;since=Date.now();return;}
 if(!seen||Date.now()-since<500)return;
 if(rows)return 'ok';
 var fresh=tiles.filter(function(t){return !listed[t.url];}),families=fresh.filter(function(t){return t.family;});
 tiles.forEach(function(t){listed[t.url]=listed[t.url]||t.out;});
 var sized=/\/[a-z0-9-]+~[^~\/]/.test(location.pathname);
 var next=!q?null:families.length?(sized?best(families):null):from?null:best(fresh);
 if(!next||next.fit===-2)return 'ok';
 from=location.href;seen=-1;next.a.click();}
(function tick(){var s;try{s=step();}catch(e){s='err';}
 if(!s&&Date.now()-t0>%d)s=Object.keys(listed).length?'partial':sent?'timeout':'nobox';
 if(s)pub(s);else setTimeout(tick,100);})();
})(%s,%s,%s);"""
_CATALOG_WAIT_S = 20.0
_ROWS_ASKED = 20  # part numbers named when a whole family is asked for
_CATALOG_RE = re.compile(
    r'<div\b[^>]*\bid="__aicad_capture"[^>]*\bdata-status="(?P<status>[^"]*)"[^>]*\bdata-url="(?P<url>[^"]*)"')
_FILE_RE = re.compile(r'<div\b[^>]*\bid="__aicad_capture"[^>]*\bdata-file="([^"]*)"')


def _catalog_page(op: str, *, query: str = "", url: str = BASE_URL + "/",
                  cad: bool = False) -> tuple[str, str, dict | None]:
    """``(content, page_url, failure)`` of the page a search, or a catalog address, opens.

    A part number is waited for by name; with ``cad``, its STEP file is chosen as well.
    """
    part = bool(_PART_NUMBER_RE.fullmatch(query))
    script = _CATALOG_JS % (int(_CATALOG_WAIT_S * 1000), json.dumps(query), json.dumps(part), json.dumps(cad))
    # A plain fetch of the same address may have cached it before it filled in.
    key = "" if cad else f"{BASE_URL}/?search={quote_query(query)}" if query else url + "#filled"
    result = _session.browser_interact(
        url, SITE, script, settle=0.3, timeout=_CATALOG_WAIT_S + 2, cache_key=key,
        cacheable=lambda page: bool((m := _CATALOG_RE.search(page)) and m.group("status") in ("ok", "none")))
    if not result.get("ok"):
        return "", url, source_failure(SITE, op, result, url=url)
    content = result.get("content", "")
    done = _CATALOG_RE.search(content)
    page_url = html.unescape(done.group("url")) if done else result.get("final_url") or url
    status = done.group("status") if done else ""
    if status == "login":
        return content, page_url, _sign_in(
            op, page_url, "McMaster lets a signed-out visitor see only so many pages, and now asks for a login.")
    if status not in ("ok", "partial", "none", "nofile"):
        return content, page_url, _page_failure(content, page_url, op) or fail(
            SITE, op, "parse_failed", "McMaster did not finish showing its results. Try again in a minute.",
            url=page_url)
    return content, page_url, None


def _sign_in(op: str, url: str, why: str) -> dict:
    return {**source_failure(SITE, op, login_required(SITE, url), url=url),
            "hint": f"{why} Sign in once with a McMaster-Carr account, then try again.",
            "next_step": "Ask the user to sign in with vendor_login(site='mcmaster'), then repeat this call."}


def _page_failure(content: str, url: str, op: str) -> dict | None:
    kind = challenge.classify_challenge(content, url)
    if kind == "captcha":
        return fail(SITE, op, "captcha", "McMaster returned a captcha challenge.", url=url)
    if kind == "2fa" or challenge.is_login_page(content, url) or is_login_wall(content, _LOGIN_WALL_MARKERS):
        return _sign_in(op, url, "McMaster asks for a login here.")
    if re.search(r'<(?:title|h1)\b[^>]*>\s*(?:access denied|request blocked)', content, re.I):
        return fail(SITE, op, "blocked", "McMaster blocked the request.", url=url)
    if is_login_wall(content, _TERMS_MARKERS):
        question = terms_confirmation_required(SITE, url, _TERMS_SUMMARY)
        return fail(SITE, op, "terms_required", _TERMS_SUMMARY, url=url,
                    ask_user=question.get("ask_user"))
    return None


class McMasterAdapter:
    key = SITE
    opens_addresses = True
    hosts = ("mcmaster.com",)
    result_kinds = ("product", "series", "category")
    cad_acquisition = True
    login_required = True
    api = False

    def search(self, query: str) -> list[dict]:
        query = query.strip()
        if _PART_NUMBER_RE.fullmatch(query.upper()):
            content, page_url, failure = _catalog_page("search", query=query.upper())
            return [failure] if failure else [
                hit for hit in _product_rows(content, page_url) if hit["sku"] == query.upper()]
        address = own_address(query, *self.hosts)
        content, page_url, failure = (_catalog_page("search", url=address) if address
                                      else _catalog_page("search", query=query))
        if failure:
            return [failure]
        return _product_rows(content, page_url) + _tiles(content)

    def acquire(self, result: dict) -> dict:
        url = result.get("url", "")
        if not url:
            return fail(SITE, "acquire", "unsupported", "Result has no product URL.")

        requested = result.get("sku") or result.get("part_number")
        url_sku = _part_number_from_url(url)
        if requested is not None and (not isinstance(requested, str) or
                                      not re.fullmatch(r"[A-Za-z0-9-]+", requested.strip())):
            return fail(SITE, "acquire", "unsupported", "A valid McMaster SKU is required.", url=url)
        requested = requested.strip().upper() if requested else ""
        if requested and url_sku and requested != url_sku.upper():
            return fail(SITE, "acquire", "unsupported",
                        "The requested SKU does not match the product URL.", url=url)
        part_number = requested or url_sku
        if not part_number:
            content, page_url, failure = _catalog_page("acquire", url=url)
            if failure:
                return failure
            rows = _product_rows(content, page_url)
            prompt = "Which exact McMaster part number should be downloaded?"
            if rows:
                prompt += " On this page: " + "; ".join(hit["title"] for hit in rows[:_ROWS_ASKED])
                prompt += f"; and {len(rows) - _ROWS_ASKED} more." if len(rows) > _ROWS_ASKED else "."
            question = {"id": "mcmaster.sku", "kind": "text", "prompt": prompt,
                        "suggested": "", "required": True,
                        "why": "Each family contains different configurable parts."}
            return fail(SITE, "acquire", "unsupported", prompt, url=url, ask_user=question)

        part_url = f"{BASE_URL}/{part_number}/"
        content, page_url, failure = _catalog_page("acquire", query=part_number, cad=True)
        if failure:
            return failure
        status = _CATALOG_RE.search(content).group("status")
        if status == "none":
            return fail(SITE, "acquire", "not_found", f"McMaster has no part {part_number}.", url=part_url)
        file_path = html.unescape(_FILE_RE.search(content).group(1))
        if not file_path:
            return fail(SITE, "acquire", "unsupported", f"McMaster has no STEP file for {part_number}.", url=part_url)
        if not file_path.startswith("/") or file_path.startswith("//"):
            return fail(SITE, "acquire", "parse_failed", "McMaster returned an invalid STEP path.", url=part_url)

        download_url = BASE_URL + urllib.parse.quote(file_path, safe="/?=&%")
        filename = urllib.parse.urlsplit(file_path).path.rsplit("/", 1)[-1]
        dest, refusal = download_path(SITE, download_url, default=f"{part_number}.step", filename=filename)
        if refusal is not None:
            return source_failure(SITE, "acquire", refusal, url=download_url)
        if not filename.lower().endswith((".step", ".stp", ".igs", ".iges")):
            return fail(SITE, "acquire", "parse_failed", "McMaster returned an invalid CAD path.", url=part_url)
        outcome = _session.browser_download(download_url, SITE, dest)
        if outcome.get("status") in (401, 403):
            return _sign_in("acquire", part_url, f"McMaster has a STEP file for {part_number}, but refused to send it.")
        if not outcome.get("ok"):
            return source_failure(SITE, "acquire", outcome, url=download_url)
        artifact_path = outcome.get("dest")
        if not artifact_path:
            return fail(SITE, "acquire", "transport_failed", "The download returned no artifact path.",
                        url=download_url)
        validation = validate_cad(artifact_path)
        if not validation.get("ok"):
            return fail(SITE, "acquire", "parse_failed",
                        f"Downloaded CAD is invalid: {validation.get('reason', '')}", url=download_url)

        row = next((hit for hit in _product_rows(content, page_url) if hit["sku"] == part_number), {})
        offer = {k: row[k] for k in ("price", "price_basis", "pack_qty", "pack_price", "listed_price") if k in row}
        return provenance_envelope(
            source_url=part_url,
            session_profile_used=outcome.get("session_profile_used", SITE),
            license_note=LICENSE_NOTE, artifact_path=str(artifact_path),
            artifact_kind="cad", format=validation["format"],
            title=result.get("title") or row.get("title") or dest.name, sku=part_number,
            currency=row.get("currency"), **offer)


ADAPTER = register(McMasterAdapter())

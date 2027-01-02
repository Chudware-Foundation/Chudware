"""GrabCAD Community model search and file acquisition.

Search asks for models that carry a STEP or IGES file, most downloaded first. The
site's own web API lists a model's files to anyone; the file itself needs the user's
GrabCAD Community sign-in, and answers with a signed link. No uploader licence is
assumed.
"""
from __future__ import annotations

import html
import os
import re
import tempfile
from pathlib import Path
from urllib.parse import quote, urlsplit

from .. import challenge, session as _session
from ..cad_validate import extract_cad, validate_cad
from . import (abs_url, download_path, fail, is_login_wall, json_content, login_required, make_hit,
               model_selection_question, provenance_envelope, quote_query, register, source_failure)
from ._retail import card_image

SITE = "grabcad"
BASE_URL = "https://grabcad.com"
ANY_FORMAT_URL_TMPL = BASE_URL + "/library?query={query}&sort=most_downloaded&per_page=48"
SEARCH_URL_TMPL = ANY_FORMAT_URL_TMPL + "&softwares=step-slash-iges"
API_URL = BASE_URL + "/community/api/v1/models/"
LICENSE_NOTE = ("GrabCAD Community models carry uploader-specific terms. "
                "Read the selected model's licence before reuse.")
_LOGIN_WALL_MARKERS = ('Log in to GrabCAD', 'id="user_email"', 'class="login-form"')
_CARD_RE = re.compile(
    r'<a\b(?=[^>]*\bclass\s*=\s*["\'][^"\']*\bmodelLink\b[^"\']*["\'])'
    r'(?=[^>]*\bhref\s*=\s*(?P<quote>["\'])(?P<href>/library/.*?)(?P=quote))[^>]*>'
    r'(?P<card>.*?)</a\s*>', re.IGNORECASE | re.DOTALL)
_PREVIEW_RE = re.compile(
    r'<img\b(?=[^>]*\bclass\s*=\s*["\'][^"\']*\bpreviewImage\b[^"\']*["\'])'
    r'(?=[^>]*\balt\s*=\s*(?P<quote>["\'])(?P<title>.*?)(?P=quote))[^>]*>', re.IGNORECASE | re.DOTALL)
# The "No CAD models found" block is in every page; it is the answer only while it shows.
_EMPTY_RE = re.compile(r'<div\b[^>]*\bng-show="[^"]*hasNoModels\(\)"(?![^>]*\bng-hide\b)[^>]*>', re.IGNORECASE)
_FORMATS = {"step": "step", "stp": "step", "iges": "iges", "igs": "iges",
            "stl": "stl", "obj": "obj", "3mf": "3mf", "fcstd": "fcstd", "zip": "zip"}
_CAD_FORMATS = frozenset(_FORMATS.values()) - {"zip"}
# Exact solids first. An archive may hold one, so it comes before the meshes.
_PREFERENCE = ("step", "iges", "zip", "3mf", "stl", "obj", "fcstd")
_SLUG_RE = re.compile(r"/library/([^/]+)/?")
_MAX_FOLDERS = 12


def _page_failure(content: str, final_url: str, op: str, url: str) -> dict | None:
    kind = challenge.classify_challenge(content, final_url)
    if kind:
        return fail(SITE, op, "captcha" if kind == "captcha" else "blocked",
                    "The site presented a browser challenge.", url=final_url)
    if challenge.is_login_page("", final_url) or is_login_wall(content, _LOGIN_WALL_MARKERS):
        return source_failure(SITE, op, login_required(SITE, url), url=url)
    return None


def _model_slug(url: str) -> str:
    try:
        parts = urlsplit(url)
        match = _SLUG_RE.fullmatch(parts.path)
        trusted = (parts.scheme == "https" and parts.hostname in {"grabcad.com", "www.grabcad.com"}
                   and parts.username is None and parts.password is None)
    except ValueError:
        return ""
    return match.group(1) if trusted and match and match.group(1) != "new" else ""


def _api(url: str, *, no_cache: bool = False) -> tuple[dict, dict | None]:
    """A JSON reply of the site's web API, or the failure that explains its absence."""
    page = _session.browser_fetch(url, SITE, no_cache=no_cache)
    if not page.get("ok"):
        return {}, source_failure(SITE, "acquire", page, url=url)
    content = page.get("content") or ""
    data = json_content(content)
    if data is None:
        return {}, (_page_failure(content, page.get("final_url") or url, "acquire", url)
                    or fail(SITE, "acquire", "parse_failed", "GrabCAD's reply was not understood.", url=url))
    return data, None


def _list_files(slug: str) -> tuple[str, list[dict], dict | None]:
    """The model's title and every file in it: ``{name, format, url}``, folders included."""
    base = f"{API_URL}{quote(slug)}/files"
    title, files, folders, seen = "", [], [("", "")], set()
    while folders and len(seen) < _MAX_FOLDERS:
        folder_id, prefix = folders.pop(0)
        seen.add(folder_id)
        data, failure = _api(f"{base}?folder_id={quote(folder_id)}" if folder_id else base)
        if failure:
            return title, files, failure
        if not isinstance(data.get("files"), list):
            return title, files, fail(SITE, "acquire", "parse_failed", "GrabCAD sent no file list.", url=base)
        path = data.get("folder_path")
        if not folder_id and isinstance(path, list) and path and isinstance(path[0], dict):
            title = str(path[0].get("name") or "")
        for item in data["files"]:
            if not isinstance(item, dict) or not item.get("name"):
                continue
            name = str(item["name"])
            extension = Path(name).suffix.lower().lstrip(".")
            files.append({"name": prefix + name, "format": _FORMATS.get(extension, extension),
                          "url": str(item.get("download_url") or "")})
        for folder in data.get("folders") or []:
            if isinstance(folder, dict) and folder.get("id") and str(folder["id"]) not in seen:
                folders.append((str(folder["id"]), f"{prefix}{folder.get('name') or folder['id']}/"))
    return title, files, None


def _signed_link(api_url: str, page_url: str) -> tuple[str, dict | None]:
    """Trade a file's API address for the download link GrabCAD gives a signed-in member."""
    if not api_url.startswith(API_URL):
        return "", fail(SITE, "acquire", "parse_failed", "GrabCAD listed no download address.", url=page_url)
    data, failure = _api(api_url, no_cache=True)
    if failure:
        return "", {**failure, "url": page_url}
    link = str(data.get("url") or "")
    try:
        parts = urlsplit(link)
        valid = parts.scheme == "https" and parts.hostname and parts.username is None and parts.password is None
    except ValueError:
        valid = False
    if not valid:
        return "", fail(SITE, "acquire", "parse_failed",
                        str(data.get("error") or "GrabCAD sent no download link."), url=page_url)
    return link, None


class GrabCADAdapter:
    key = SITE
    hosts = ("grabcad.com",)
    result_kinds = ("model",)
    cad_acquisition = True
    login_required = True
    api = False

    def search(self, query: str) -> list[dict]:
        hits = self._search(SEARCH_URL_TMPL, query, exact=True)
        # Nothing with a STEP or IGES file: show what there is rather than nothing.
        return hits or self._search(ANY_FORMAT_URL_TMPL, query, exact=False)

    def _search(self, template: str, query: str, *, exact: bool) -> list[dict]:
        url = template.format(query=quote_query(query))
        page = _session.browser_fetch(url, SITE)
        if not page.get("ok"):
            return [source_failure(SITE, "search", page, url=url)]
        content = page.get("content", "")
        final_url = page.get("final_url") or url
        failure = _page_failure(content, final_url, "search", url)
        if failure:
            return [failure]
        hits = []
        seen: set[str] = set()
        for match in _CARD_RE.finditer(content):
            href = abs_url(final_url, html.unescape(match.group("href")))
            if not href or urlsplit(href).path.rstrip('/') == "/library/new" or href in seen:
                continue
            preview = _PREVIEW_RE.search(match.group("card"))
            if not preview:
                continue
            title = html.unescape(preview.group("title")).strip()
            if not title:
                continue
            seen.add(href)
            hits.append(make_hit(SITE, title=title, url=href, kind="model",
                                 thumbnail=card_image(preview.group(0), final_url),
                                 model_available=True if exact else None,
                                 model_formats=["STEP or IGES"] if exact else None))
        if not hits and not _EMPTY_RE.search(content):
            return [fail(SITE, "search", "parse_failed", "No recognizable model cards on the page.", url=url)]
        return hits

    def acquire(self, result: dict) -> dict:
        url = result.get("url", "")
        if not url:
            return fail(SITE, "acquire", "not_found", "Result has no URL.")
        requested = str(result.get("requested_format") or result.get("format") or "").strip().lower().lstrip('.')
        requested = _FORMATS.get(requested, requested)
        if requested and requested not in _CAD_FORMATS:
            return fail(SITE, "acquire", "unsupported", "Requested CAD format is not supported.", url=url)
        slug = _model_slug(url)
        if not slug:
            return fail(SITE, "acquire", "unsupported", "Expected a GrabCAD model page.", url=url)
        title, files, failure = _list_files(slug)
        if failure:
            return {**failure, "url": url}
        title = result.get("title") or title
        listed = {"title": title, "files": [{"name": item["name"], "format": item["format"]} for item in files]}
        member = result.get("archive_member")
        filename = str(result.get("filename") or "").strip().casefold()
        usable = [item for item in files if item["format"] in _PREFERENCE
                  and (not filename or item["name"].casefold() == filename)
                  and (not member or item["format"] == "zip")
                  and (not requested or item["format"] in {requested, "zip"})]
        if requested:
            candidates = [item for item in usable if item["format"] == requested] or usable
        else:
            # One solid of each name, STEP before IGES. Without any, the best of the rest.
            usable.sort(key=lambda item: _PREFERENCE.index(item["format"]))
            solids: dict[str, dict] = {}
            for item in usable:
                if item["format"] in ("step", "iges"):
                    solids.setdefault(item["name"].rsplit(".", 1)[0].casefold(), item)
            candidates = list(solids.values()) or [item for item in usable if item["format"] == usable[0]["format"]]
        if not candidates:
            kinds = ", ".join(sorted({item["format"] for item in files if item["format"]})) or "none"
            return {**fail(SITE, "acquire", "unsupported",
                           f"This model has no {requested.upper() or 'importable CAD'} file. Files listed: {kinds}.",
                           url=url), **listed}
        if len(candidates) != 1:
            names = [item["name"] for item in candidates]
            if len({name.casefold() for name in names}) != len(names):
                return {**fail(SITE, "acquire", "unsupported",
                               "The model lists several files under one name; download it from its page.", url=url),
                        **listed}
            return {**fail(SITE, "acquire", "unsupported",
                           "The model has multiple matching files; specify an exact filename.", url=url,
                           ask_user=model_selection_question(SITE, url, names)),
                    "candidates": names, "selection_field": "filename", **listed}
        chosen = candidates[0]
        link_format = chosen["format"]
        download_url, failure = _signed_link(chosen["url"], url)
        if failure:
            if failure["reason"] == "login_required":
                failure.update(
                    hint=f"{chosen['name']} is there, but GrabCAD gives files only to signed-in members. Sign in once "
                         "with a free GrabCAD Community account, then try again.",
                    next_step="Ask the user to sign in with vendor_login(site='grabcad'), then repeat this call.",
                    ask_user=login_required(SITE, url)["ask_user"])
            return {**failure, **listed}
        # The name comes from the listing, never from the signed link.
        dest, refusal = download_path(SITE, url, filename=chosen["name"].rsplit("/", 1)[-1])
        if refusal is not None:
            return source_failure(SITE, "acquire", refusal, url=url)
        try:
            fd, staged = tempfile.mkstemp(prefix=dest.stem + "-", suffix=dest.suffix, dir=dest.parent)
            os.close(fd)
        except OSError as exc:
            return fail(SITE, "acquire", "transport_failed", str(exc), url=url)
        keep = False
        try:
            outcome = _session.browser_download(download_url, SITE, Path(staged))
            if not outcome.get("ok"):
                return source_failure(SITE, "acquire", outcome, url=url)
            extracted = extract_cad(staged, requested_format=requested or None,
                                    requested_member=member)
            if not extracted["ok"]:
                if extracted.get("candidates"):
                    names = extracted["candidates"]
                    return {**fail(SITE, "acquire", "unsupported",
                                   "The archive contains multiple CAD files; select an archive member.",
                                   url=url, ask_user=model_selection_question(SITE, url, names)),
                            "candidates": names, "selection_field": "archive_member"}
                if link_format == "zip" and (requested or member):
                    available = validate_cad(staged)
                    if available["ok"] or available.get("candidates"):
                        return fail(SITE, "acquire", "unsupported",
                                    "The archive does not contain the requested CAD file.", url=url)
                return fail(SITE, "acquire", "parse_failed", extracted["reason"], url=url)
            keep = True
            extras = {key: extracted[key] for key in ("archive_path", "member") if key in extracted}
            return provenance_envelope(source_url=url, session_profile_used=outcome.get("session_profile_used", SITE),
                                       license_note=LICENSE_NOTE, artifact_path=extracted["artifact_path"],
                                       artifact_kind="cad", format=extracted["format"],
                                       **listed, **extras)
        finally:
            if not keep:
                Path(staged).unlink(missing_ok=True)


ADAPTER = register(GrabCADAdapter())

"""Parts the user saves by hand: a product link, a CAD file they downloaded, or both.

They live in the vendor-part registry (``vendor_parts``) with ``saved: true``. Nothing here
contacts a website: the vendor, name and number are read from the text of the link, so a
vendor that refuses automated requests makes no difference. See contracts/parts.md §15.
"""
from __future__ import annotations

import logging
import math
import os
import re
import shutil
import tempfile
import time
import urllib.parse
from dataclasses import asdict
from pathlib import Path
from typing import Callable

from services.parts import vendor_parts
from services.parts.vendor_parts import VendorPart, slug

log = logging.getLogger(__name__)

#: Formats the engine imports. A ZIP holding one of them is unpacked.
CAD_SUFFIXES = (".step", ".stp", ".iges", ".igs", ".brep", ".stl", ".3mf", ".obj", ".zip")

_LIMITS = {"name": 200, "supplier": 100, "part_number": 120, "notes": 2000}
_TRACKING = re.compile(r"^(utm_.*|gclid|gbraid|wbraid|fbclid|msclkid|dclid|_ga|mc_[ce]id|ref|ref_)$", re.I)
_NUMBER_KEYS = ("sku", "partnumber", "part_number", "partno", "pn", "mpn", "itemnumber", "hissucode")


class SavedPartError(ValueError):
    """A save the user can correct. ``reason`` is a code, ``hint`` is the sentence to show."""

    def __init__(self, reason: str, hint: str, **extra):
        super().__init__(hint)
        self.reply = {"ok": False, "reason": reason, "hint": hint, **extra}


def clean_link(value: object) -> str:
    """The product link without tracking parameters, or "" when there is none."""
    text = str(value or "").strip()
    if not text:
        return ""
    if "://" not in text and re.match(r"^[\w-]+(\.[\w-]+)+(/|$)", text):
        text = "https://" + text
    try:
        url = urllib.parse.urlsplit(text)
        valid = (url.scheme.lower() in ("http", "https") and url.hostname and "." in url.hostname
                 and not url.username and not url.password)
    except ValueError:
        valid = False
    if not valid or len(text) > 2048 or re.search(r"[\s\x00-\x1f]", text):
        raise SavedPartError("invalid_link", "That is not a web address. Copy it from your browser's address bar.")
    query = "&".join(part for part in url.query.split("&")
                     if part and not _TRACKING.match(part.split("=", 1)[0]))
    return urllib.parse.urlunsplit((url.scheme.lower(), url.netloc, url.path, query, ""))


def _vendor_name(host: str) -> str:
    from services.parts.gui_rpc import _SITE_DOMAINS, _site_label
    for key, domain in _SITE_DOMAINS.items():
        if host == domain or host.endswith("." + domain):
            return _site_label(key)
    return host.removeprefix("www.")


def _words(text: str) -> str:
    return re.sub(r"[-_+\s]+", " ", text).strip()


def _looks_like_number(text: str) -> bool:
    return bool(re.fullmatch(r"(?=.*\d)[A-Za-z0-9.]{4,24}", text))


def describe(product_url: str = "", cad_path: str = "") -> dict:
    """What the link's text and the file's name say about a part. Every value is a guess."""
    link = clean_link(product_url)
    name = number = supplier = ""
    if link:
        url = urllib.parse.urlsplit(link)
        supplier = _vendor_name((url.hostname or "").lower())
        segments = [re.sub(r"\.(html?|aspx?|php|jsp)$", "", urllib.parse.unquote(s), flags=re.I)
                    for s in url.path.split("/")]
        segments = [s for s in segments if s and "=" not in s]
        query = {k.lower(): v for k, v in urllib.parse.parse_qsl(url.query)}
        number = next((query[k] for k in _NUMBER_KEYS if query.get(k)), "")
        slugs = [s for s in segments if re.search(r"[-_+ ]", s) and re.search(r"[A-Za-z]{2}", s)]
        longest = max(slugs, key=len, default="")
        if not number:
            whole = [s for s in segments if _looks_like_number(s)]
            # "NE555P/277057": the maker's number says more than the shop's own.
            number = next((s for s in reversed(whole) if re.search(r"[A-Za-z]", s)),
                          whole[-1] if whole else "")
        if not number and longest:
            tail = re.split(r"[-_+ ]", longest)[-1]
            if _looks_like_number(tail):
                number, longest = tail, longest[:-len(tail)]
        name = _words(longest)
    if cad_path:
        stem = Path(cad_path).stem
        if not name:
            name = _words(stem)
        if not number and _looks_like_number(stem):
            number = stem
    return {"product_url": link, "supplier": supplier[:_LIMITS["supplier"]],
            "name": name[:_LIMITS["name"]], "part_number": number[:_LIMITS["part_number"]]}


def _text(params: dict, key: str) -> str:
    return re.sub(r"[\x00-\x08\x0b-\x1f]", " ", str(params.get(key) or "")).strip()[:_LIMITS[key]]


def _price(value: object) -> float | None:
    if value in (None, ""):
        return None
    try:
        price = float(value)
    except (TypeError, ValueError):
        price = -1.0
    if not math.isfinite(price) or price < 0:
        raise SavedPartError("invalid_price", "The price must be a number.")
    return price or None


def _checked_cad(cad_path: str, member: str | None, staging: Path) -> Path:
    """The CAD file to keep: the file itself, or the one model inside a ZIP."""
    from services.browser.cad_validate import MAX_CAD_BYTES, extract_cad
    src = Path(os.path.expandvars(os.path.expanduser(cad_path)))
    suffix = src.suffix.lower()
    if not src.is_file():
        raise SavedPartError("file_missing", f"{src.name or 'The CAD file'} could not be found.")
    if suffix not in CAD_SUFFIXES:
        raise SavedPartError("unsupported_cad", "Choose a STEP, IGES, BREP, STL, 3MF or OBJ file, or a ZIP with one inside.")
    if suffix == ".brep":
        with src.open("rb") as stream:
            head = stream.read(4096)
        if b"CASCADE Topology" not in head and b"DBRep_DrawableShape" not in head:
            raise SavedPartError("invalid_cad", f"{src.name} is not a BREP model.")
        if src.stat().st_size > MAX_CAD_BYTES:
            raise SavedPartError("invalid_cad", f"{src.name} is too large.")
        return src
    checked = extract_cad(src, requested_member=member or None, dest_dir=staging)
    if checked.get("candidates"):
        raise SavedPartError("choose_model", f"{src.name} holds several models. Choose one.",
                             candidates=checked["candidates"])
    if str(checked.get("reason")).startswith("HTML, PDF"):
        raise SavedPartError("invalid_cad", f"{src.name} is a web page or document, not a CAD model. "
                                            "Sites often send their sign-in page instead: download it again.")
    if not checked.get("ok"):
        raise SavedPartError("invalid_cad", f"{src.name} cannot be used: {checked.get('reason') or 'not a CAD model'}.")
    return Path(checked["artifact_path"])


def _own_file(row: dict) -> Path | None:
    """The row's CAD file when it is our copy, never a file in the user's own folders."""
    if not row.get("cad_path") or row.get("source") == "library":
        return None
    path = Path(row["cad_path"])
    try:
        root = vendor_parts.paths.VENDOR_PARTS.resolve()
        return path if path.resolve().is_relative_to(root) else None
    except OSError:
        return None


def _another_part(row: dict | None, number: str, link: str, staged: Path | None) -> bool:
    """Whether a part that only shares its name or its key with ``row`` is a different one."""
    if row is None:
        return False
    if str(row.get("part_number")).casefold() != number.casefold():
        return True   # a key keeps only plain letters, so names in other scripts can share one
    same_link = bool(link) and link == row.get("product_url")
    return not same_link and bool((link and row.get("product_url")) or (staged and row.get("cad_path")))


def _discard(path: Path | None) -> None:
    if path is None:
        return
    try:
        path.unlink(missing_ok=True)
        path.parent.rmdir()
        path.parent.parent.rmdir()
    except OSError:
        pass  # in use, or the folder still holds another part


def _record(row: dict) -> dict:
    from services.parts.adapters.local_library_adapter import _vendor_row_to_record
    return _vendor_row_to_record(row) or {}


def _find(index: dict[str, dict], part_id: str) -> str:
    key = next((k for k, row in index.items()
                if row.get("saved") and _record(row).get("part_id") == part_id), "")
    if not key:
        raise SavedPartError("not_saved", "That part is not one of your saved parts any more.")
    return key


def save(params: dict) -> dict:
    """Save a new part, or with ``id`` replace what a saved one says.

    Saving a part that is already there adds to it, which is how a downloaded CAD file joins
    a link saved earlier. Returns ``{"record", "updated"}``.
    """
    part_id = str(params.get("id") or "")
    cad_path = str(params.get("cad_path") or "").strip()
    link = clean_link(params.get("product_url"))
    if not (link or cad_path or part_id):
        raise SavedPartError("nothing_to_save", "Add a product link or a CAD file.")
    guess = describe(link, cad_path)
    fields = {"description": _text(params, "name"), "notes": _text(params, "notes"), "product_url": link}
    supplier, number = _text(params, "supplier"), _text(params, "part_number")
    price = _price(params.get("price"))
    if not part_id:
        fields["description"] = fields["description"] or guess["name"]
        supplier = supplier or guess["supplier"]
        number = number or guess["part_number"]
    supplier = supplier or "library"
    named_only = not number   # the name stands in for the number, so it need not be unique
    number = number or fields["description"]
    if not number:
        raise SavedPartError("name_required", "Give the part a name or a part number.")
    image = str(params.get("image_url") or "")
    if image.startswith("https://") and len(image) <= 2048:
        fields["image_url"] = image

    root = vendor_parts.paths.VENDOR_PARTS
    root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".saving-", dir=root) as folder:
        staging, staged = Path(folder), None
        if cad_path:
            source = _checked_cad(cad_path, params.get("member"), staging)
            staged = staging / f"model{source.suffix.lower()}"
            shutil.copyfile(source, staged)
        with vendor_parts._registry_lock():  # noqa: SLF001 — same package
            index = vendor_parts._load_index()  # noqa: SLF001
            old_key = _find(index, part_id) if part_id else ""
            key = f"{slug(supplier)}::{slug(number)}"
            base, copy = number, 1
            while named_only and not part_id and _another_part(index.get(key), number, link, staged):
                copy += 1
                number = f"{base} {copy}"
                key = f"{slug(supplier)}::{slug(number)}"
            target = index.get(key)
            if target is not None and key != old_key:
                same = (str(target.get("supplier")).casefold() == supplier.casefold()
                        and str(target.get("part_number")).casefold() == number.casefold())
                if part_id or not same or target.get("part_record"):
                    raise SavedPartError("already_in_library",
                                         f"{target.get('supplier')} {target.get('part_number')} is already in your "
                                         "library. Use a different part number.")
            old = index.get(old_key or key) or {}
            watched = old.get("source") == "library"
            if watched and (staged or (part_id and key != old_key)):
                raise SavedPartError("watched_file", "This part comes from a file in your parts library folder. "
                                                     "Change the file there.")
            row = dict(old) or asdict(VendorPart(supplier=supplier, part_number=number))
            if part_id:
                row.update(supplier=supplier, part_number=number)
            row["saved"] = True
            for field, value in fields.items():
                if value or part_id:
                    row[field] = value
            if price != row.get("unit_price") and (price is not None or part_id):
                row.update(unit_price=price, price_breaks=[], fetched_ts=time.time() if price else None,
                           currency=_currency(params.get("currency")))
            replaced = None
            current = _own_file(row)
            moving = old_key and key != old_key and current is not None and current.is_file()
            if staged or moving:
                origin = staged or current
                part = VendorPart(supplier=row["supplier"], part_number=row["part_number"])
                dest = vendor_parts._part_dir(part) / (  # noqa: SLF001
                    vendor_parts.folder_name(row["part_number"]) + origin.suffix.lower())
                dest.parent.mkdir(parents=True, exist_ok=True)
                try:
                    if staged:
                        os.replace(staged, dest)
                    else:
                        # Copied, so the old entry stays whole if the index cannot be written.
                        shutil.copyfile(current, dest)
                except OSError as exc:
                    raise SavedPartError("file_in_use", "The CAD file could not be stored. Close any program that has "
                                                       f"this part's file open, then save again. ({exc.strerror or exc})") from exc
                row.update(cad_path=str(dest), cad_format=dest.suffix.lstrip(".").replace("stp", "step")
                           .replace("igs", "iges"), source_mtime=dest.stat().st_mtime)
                if staged:
                    row["source"] = "manual"
                replaced = current if current and current != dest else None
            if old_key and old_key != key:
                index.pop(old_key)
            index[key] = row
            vendor_parts._write_index(index)  # noqa: SLF001
            _discard(replaced)
    vendor_parts._rebuild_parts_index()  # noqa: SLF001
    return {"record": _record(row), "updated": bool(old)}


def _currency(value: object) -> str:
    code = str(value or "USD").strip().upper()
    return code if re.fullmatch(r"[A-Z]{3}", code) else "USD"


def remove(part_id: str) -> None:
    """Take a saved part out of the library, with our copy of its CAD file.

    A part from the user's own folder only loses what was saved with it.
    """
    with vendor_parts._registry_lock():  # noqa: SLF001
        index = vendor_parts._load_index()  # noqa: SLF001
        key = _find(index, part_id)
        row = index[key]
        own = _own_file(row)
        if row.get("source") == "library":
            for field in ("saved", "notes", "image_url"):
                row.pop(field, None)
            row["product_url"] = ""
        else:
            index.pop(key)
        vendor_parts._write_index(index)  # noqa: SLF001
        _discard(own)
    vendor_parts._rebuild_parts_index()  # noqa: SLF001


def records(query: str = "") -> list[dict]:
    """Saved parts holding every word of ``query``, newest first."""
    words = query.casefold().split()
    rows = [row for row in vendor_parts.list_parts() if row.get("saved")]
    rows.sort(key=lambda row: float(row.get("added_ts") or 0.0), reverse=True)
    return [_record(row) for row in rows
            if all(word in " ".join(str(row.get(k) or "") for k in (
                "supplier", "part_number", "description", "notes", "product_url")).casefold() for word in words)]


def copy_of(product_url: str) -> dict | None:
    """The saved part with a CAD file that came from this page, if there is one."""
    try:
        link = clean_link(product_url)
    except SavedPartError:
        return None
    return next((_record(row) for row in vendor_parts.list_parts()
                 if link and row.get("saved") and row.get("product_url") == link
                 and row.get("cad_path") and Path(row["cad_path"]).is_file()), None)


def keep_download(*, product_url: str, name: str, cad_path: str, site: str = "", image_url: str = "",
                  notes: str = "") -> str:
    """Save a CAD model fetched from its page, so the next search finds it. Returns its part_id.

    The caller already has the file, so a library that cannot be written only costs the copy.
    """
    from services.agent.request_context import in_cell
    if in_cell():
        return ""
    try:
        from services.parts.gui_rpc import _site_label
        return str(save({"product_url": product_url, "name": name, "cad_path": cad_path, "image_url": image_url,
                         "supplier": _site_label(site) if site else "", "notes": notes})["record"].get("part_id") or "")
    except Exception as exc:  # noqa: BLE001
        log.warning("could not keep %s in the parts library: %s", product_url, exc)
        return ""


def _reply(action: Callable[[], dict]) -> dict:
    try:
        return {"ok": True, **action()}
    except SavedPartError as exc:
        return exc.reply
    except Exception as exc:  # noqa: BLE001 — a full disk or a broken registry, told to the user
        return {"ok": False, "reason": "save_failed", "hint": f"Your library could not be changed: {exc}"}


def _parts_saved_describe(params: dict, _emit: Callable) -> dict:
    p = params or {}
    return _reply(lambda: describe(str(p.get("product_url") or ""), str(p.get("cad_path") or "")))


def _parts_saved_save(params: dict, _emit: Callable) -> dict:
    def run() -> dict:
        from services.parts.gui_rpc import _record_to_item
        done = save(params or {})
        return {"part": _record_to_item(done["record"]), "updated": done["updated"]}
    return _reply(run)


def _parts_saved_remove(params: dict, _emit: Callable) -> dict:
    def run() -> dict:
        remove(str((params or {}).get("id") or ""))
        return {}
    return _reply(run)


WORKER_METHODS = {
    "parts_saved_describe": _parts_saved_describe,
    "parts_saved_save": _parts_saved_save,
    "parts_saved_remove": _parts_saved_remove,
}

"""Shared identity-aware relevance for local and live parts search."""
from __future__ import annotations

import re
from functools import lru_cache
from pathlib import Path

from .fulfillment import dispatch_rank, shipment
from .query_norm import canonical_names, singular, strip_bearing_suffix
from .vendor_names import without_vendor

_WORD = re.compile(r"[a-z0-9]+")
_NEMA = re.compile(r"(?<![a-z0-9])nema\s*[- ]?\s*(\d+)(?![a-z0-9])", re.I)
_CODE = re.compile(
    r"(?<![a-z0-9])(?:[a-z]*\d+[a-z0-9]*(?:[-/][a-z0-9]+)+|"
    r"[a-z]+\d+(?:\.\d+)?(?:\s*[x×]\s*\d+(?:\.\d+)?)?|\d+[a-z]*)(?![a-z0-9])",
    re.I,
)
_STOP_WORDS = {"a", "an", "and", "the", "for", "of", "with", "in", "mm", "inch", "inches"}
_ACCESSORY_WORDS = {"adapter", "adaptor", "lubricant", "grease", "mount", "mounts",
                    "holder", "housing", "bracket", "kit", "clip", "arm", "arms",
                    "horn", "pulley", "finger", "claw", "cover", "support", "gear",
                    "gears", "pan", "tilt", "turret", "turet", "base", "tool",
                    "pusher", "helper", "removal", "applicator", "spool", "stand", "mod",
                    "label", "labels", "spacer", "gearbox"}


@lru_cache(maxsize=512)
def _query_parts(query: str) -> tuple[tuple[re.Pattern, ...], tuple[str, ...]]:
    """Compile identifiers separately from descriptive words.

    A NEMA frame is a single identity, not a loose match on an unrelated '17'.
    Thread lengths may be written M3x10 or M3 x 10. Bearing shield suffixes are
    accepted, but another numeric size (6080, 1608, M30) is never a match.
    """
    remaining = strip_bearing_suffix(query.casefold())
    patterns = []
    for match in _NEMA.finditer(remaining):
        patterns.append(re.compile(rf"(?<![a-z0-9])nema\s*[- ]?\s*{match.group(1)}(?![a-z0-9])", re.I))
    remaining = _NEMA.sub(" ", remaining)
    for match in _CODE.finditer(remaining):
        code = re.sub(r"\s+", "", match.group()).replace("×", "x")
        if "x" in code and re.fullmatch(r"m\d+(?:\.\d+)?x\d+(?:\.\d+)?", code):
            thread, length = code.split("x", 1)
            body = rf"{re.escape(thread)}\s*[x×]\s*{re.escape(length)}"
            suffix = r"(?![a-z0-9]|\.\d)"
        else:
            body = re.escape(code)
            if re.fullmatch(r"m\d+(?:\.\d+)?", code):
                suffix = r"(?!\.\d)(?=$|[^a-z0-9]|x\s*\d)"
            elif code.isdigit():
                suffix = r"(?![./]\d)(?=$|[^a-z0-9]|(?:zz|z|2rs|rs|2rsh|2z|llu|llb)(?![a-z0-9]))"
            else:
                suffix = r"(?![a-z0-9])"
        patterns.append(re.compile(rf"(?<![a-z0-9]){body}{suffix}", re.I))
    remaining = _CODE.sub(" ", remaining)
    words = [word for word in _WORD.findall(remaining) if word not in _STOP_WORDS]
    return tuple(patterns), tuple(words)


def _identity_text(rec: dict) -> str:
    params = rec.get("params") or {}
    if not isinstance(params, dict):
        params = {}
    return " ".join(str(value or "") for value in (
        rec.get("title"), rec.get("designation"), rec.get("standard"),
        params.get("sku"), params.get("mpn"), params.get("part_number"),
        params.get("model_file"), *(rec.get("aliases") or []),
        rec.get("description") or params.get("description"),
    )).casefold()


def identifiers_match(text: str, query: str) -> bool:
    """True only if the query contains identifiers and all match as tokens."""
    identifiers, _ = _query_parts(query)
    return bool(identifiers) and all(pattern.search(text) for pattern in identifiers)


def _asked_of(rec: dict, query: str) -> str:
    """What ``query`` asks of this live result: the name of its own vendor is met by where it comes from."""
    return without_vendor(query, _site(rec)) if rec.get("source") == "live" and _site(rec) else query


def _site(rec: dict) -> str:
    params = rec.get("params") if isinstance(rec.get("params"), dict) else {}
    site = str(params.get("site") or "")
    if not site and str(rec.get("part_id") or "").startswith("catalog:"):
        site = str(rec["part_id"])[len("catalog:"):].split("::", 1)[0]
    return site


def has_identifiers(query: str) -> bool:
    return bool(_query_parts(query)[0])


_DIM = re.compile(
    r"(?<![\w./-])(?:(\d+)[ -]+)?(\d+/\d+|\d*\.?\d+)(?:\s*-?\s*(mm|millimet(?:er|re)s?|inch(?:es)?|in|\")"
    r"(?![a-z0-9])|(?![\w/.-]))", re.I)
_BORE_WORDS = {"bore", "id", "inner", "inside", "shaft"}
_OD_WORDS = {"od", "outer", "outside"}
_BORE_KEYS = {"bore", "bore_mm", "bore_a_mm", "bore_b_mm", "id_mm", "inner_d", "shaft_dia_mm"}
_OD_KEYS = {"od_mm", "outer_d", "diameter_mm"}
_SIZE_KEYS = _BORE_KEYS | _OD_KEYS | {
    "width", "width_mm", "thickness", "thickness_mm", "wall_mm", "belt_width_mm", "length_mm",
    "body_length_mm", "cs_mm", "across_flats_mm"}


@lru_cache(maxsize=512)
def _query_sizes(query: str) -> tuple[tuple[tuple[str, float], ...], str]:
    """``((role, mm), ...)`` for each size with a unit, and the query without them.

    A fraction needs no unit (``1/2 elbow`` is inches); a plain number does. The
    role is "bore", "od" or "" from the word beside the size.
    """
    sizes, rest, end = [], [], 0
    shaft_size = False
    text = query.casefold()
    for match in _DIM.finditer(text):
        whole, number, unit = match.groups()
        if unit is None and "/" not in number:
            continue
        if "/" in number:
            top, bottom = number.split("/")
            if not int(bottom):
                continue
            value = int(top) / int(bottom) + int(whole or 0)
        else:
            value = float(number)
            if whole:  # two separate numbers, not "1 1/2"
                rest.append(text[end:match.start()] + whole + " ")
                end = match.end()
        value *= 1.0 if unit and unit.startswith("m") else 25.4
        if value <= 0:
            continue
        before = _WORD.findall(text[:match.start()])[-1:]
        after = _WORD.findall(text[match.end():])[:1]
        beside = {*before, *after}
        shaft_size |= "shaft" in beside
        role = "od" if _OD_WORDS & beside else "bore" if _BORE_WORDS & beside else ""
        sizes.append((role, value))
        rest.append(text[end:match.start()])
        end = match.end()
    rest.append(text[end:])
    words = " ".join("".join(rest).split())
    if sizes:
        drop = (_BORE_WORDS - {"shaft"}) | _OD_WORDS | _STOP_WORDS | {"diameter", "to"}
        kept = [word for word in words.split() if word not in drop]
        # "bearing for 8mm shaft" asks for a bearing; "8mm shaft" asks for a shaft.
        if shaft_size and len(kept) > 1:
            kept = [word for word in kept if word != "shaft"]
        words = " ".join(kept)
    return tuple(sizes), words


def has_sizes(query: str) -> bool:
    return bool(_query_sizes(query)[0])


def _size_error(rec: dict, query: str) -> float | None:
    """Worst relative difference between the sizes asked for and the record's own.

    None when the query has no sizes or the record carries none to compare.
    """
    sizes, _ = _query_sizes(query)
    params = rec.get("params")
    if not sizes or not isinstance(params, dict):
        return None
    worst = 0.0
    # Bearings and O-rings are asked for by the shaft they fit.
    by_bore = len(sizes) == 1 and ("inner_d" in params or "cs_mm" in params)
    for role, wanted in sizes:
        if by_bore and not role:
            role = "bore"
        keys = {"bore": _BORE_KEYS, "od": _OD_KEYS}.get(role, _SIZE_KEYS)
        have = [float(params[key]) for key in keys
                if isinstance(params.get(key), (int, float)) and params[key] > 0]
        if isinstance(params.get("nps"), (int, float)):  # pipe fittings go by nominal size
            have = [float(params["nps"]) * 25.4]
        named = re.fullmatch(r"(\d+(?:\.\d+)?) mm", str(rec.get("designation") or ""))
        if named:
            have.append(float(named.group(1)))
        if not have:
            return None
        worst = max(worst, min(abs(value - wanted) / wanted for value in have))
    return worst


def _is_model(rec: dict) -> bool:
    return rec.get("source") == "live" and (rec.get("params") or {}).get("kind") == "model"


def _has_solid(rec: dict) -> bool:
    """Whether a live record is known to come as an exact solid, not only as a mesh."""
    formats = (rec.get("params") or {}).get("model_formats") or []
    return any(name in str(fmt).casefold() for fmt in formats for name in ("step", "iges"))


def sort_key(rec: dict, query: str, score: int | None = None) -> tuple:
    """Best first: score, then nearest size, then a model known to be a solid, then the
    plainest name ("Flat Washer" before "Split Lock Washer" for a query that names neither)."""
    if "://" in query:
        return ()  # keep the page's own order
    error = _size_error(rec, query)
    name, extra = canonical_names(query), float("inf")
    title = str(rec.get("title") or "").casefold()
    # A bare "M8" names no kind of part, so there is no plainest one.
    if (rec.get("source") != "live" or _is_model(rec)) and any(_word_matches(word, title) for word in _query_parts(name)[1]):
        asked = set(_WORD.findall(name))
        extra = sum(word not in asked for word in _WORD.findall(title))
    return (-(score_record(rec, query) if score is None else score),
            error if error is not None else float("inf"), _is_model(rec) and not _has_solid(rec), extra,
            dispatch_rank(shipment(rec).get("shipping_status", "")) if rec.get("source") == "live" else 0)


def unmatched_words(records: list[dict], query: str) -> list[str]:
    """Descriptive query words missing from the best of ``records``."""
    if "://" in query:
        return []
    sizes, rest = _query_sizes(canonical_names(query))
    words = _query_parts(rest if sizes else canonical_names(query))[1]
    words = [word for word in dict.fromkeys(words) if len(word) > 1]
    missing = [[word for word in words if word in _WORD.findall(canonical_names(_asked_of(rec, query)).casefold())
                and not _word_matches(word, _identity_text(rec))] for rec in records]
    return min(missing, key=len, default=words)


@lru_cache(maxsize=512)
def _word_pattern(word: str) -> re.Pattern:
    # Most catalog titles use the plural form of the user's component name.
    word = singular(word)
    return re.compile(rf"(?<![a-z0-9]){re.escape(word)}(?:s|es)?(?![a-z0-9])")


def _word_matches(word: str, text: str) -> bool:
    return bool(_word_pattern(word).search(text))


def descriptive_relevant(rec: dict, query: str) -> bool:
    """Keep neighboring local sizes only when they still describe the part."""
    query = canonical_names(query)
    sizes, rest = _query_sizes(query)
    identifiers, words = _query_parts(query)
    if sizes:
        words = _query_parts(rest)[1]
    if not identifiers or not words:
        return True
    text = _identity_text(rec)
    return sum(_word_matches(word, text) for word in words) >= max(1, (len(words) + 1) // 2)


def live_relevant(rec: dict, query: str) -> bool:
    """Require all requested identity tokens and meaningful descriptive coverage.

    Unidentified live results are never substituted for an explicitly requested
    designation; local neighboring sizes may still fill unused result slots.
    """
    if not query.strip() or "://" in query:  # an address asks for everything on its page
        return True
    query = _asked_of(rec, query)
    identifiers, words = _query_parts(query)
    text = _identity_text(rec)
    if not all(pattern.search(text) for pattern in identifiers):
        return False
    if identifiers and words and _site(rec) in {"grabcad", "printables", "makerworld", "3dcontentcentral"}:
        title_words = set(_WORD.findall(str(rec.get("title") or "").casefold()))
        if (_ACCESSORY_WORDS & title_words) - set(_WORD.findall(query.casefold())):
            return False
    # Community models often describe an assembly *using* the searched part,
    # not the part itself (e.g. a fixture \"with 608 bearing\"). The identifier
    # must identify the subject, unless the user explicitly asked for that
    # relationship.
    if identifiers and not ({"for", "with", "using"} & set(_WORD.findall(query.casefold()))):
        title = str(rec.get("title") or "").casefold()
        positions = [match.start() for pattern in identifiers if (match := pattern.search(title))]
        if positions and re.search(r"\b(?:for|with|using)\b", title[:min(positions)]):
            return False
    if not words:
        return bool(identifiers)
    matched = sum(_word_matches(word, text) for word in words)
    return matched >= max(1, (len(words) + 1) // 2)


def score_record(rec: dict, query: str) -> int:
    """Rank exact identities ahead of neighboring sizes, preserving GUI scoring."""
    query = _asked_of(rec, query)
    if rec.get("source") != "live":
        query = canonical_names(query)
        error = _size_error(rec, query)
        if error is not None:
            # Compared as numbers, so the digits must not also match as words.
            rest = _query_sizes(query)[1]
            score = score_record(rec, rest) if rest else 40
            return min(95, max(50, score + 10)) if score and error <= 0.01 else min(49, score)
    terms = _WORD.findall(query.casefold())
    if not terms:
        return 0
    name = str(rec.get("title") or "").casefold()
    designation = str(rec.get("designation") or "").casefold()
    text = _identity_text(rec)
    matched = sum(_word_matches(term, text) for term in terms)
    if query.casefold().strip() == designation:
        return 100
    if not matched:
        # NEMA17 and NEMA 17 are equivalent even when tokenization differs.
        identifiers, _ = _query_parts(query)
        if not identifiers or not all(pattern.search(text) for pattern in identifiers):
            return 0
    identity_match = any(_word_matches(term, designation) for term in terms)
    score = min(95, round(70 * matched / len(terms)) +
                (15 if query.casefold().strip() in name else 0) +
                (20 if identity_match else 0))
    # An alias can make a different part discoverable, but the displayed
    # identity is stronger evidence of the requested component type.
    primary = f"{name} {designation}"
    alias_only = sum(_word_matches(term, text) and not _word_matches(term, primary)
                     for term in terms)
    score = max(0, score - min(25, 5 * alias_only))
    if rec.get("domain") == "catalog" and rec.get("source") == "live":
        title_words = set(_WORD.findall(name))
        filename = str((rec.get("params") or {}).get("model_file") or "").casefold()
        file_words = set(_WORD.findall(filename))
        if (rec.get("params") or {}).get("kind") == "page":
            return min(score, 20)  # an article that names the part is not the part
        if matched and _is_model(rec) and _has_solid(rec):
            # A mesh of the same name cannot be edited; the library's own exact part (90) stays first.
            score = max(score, min(89, score + 15))
        unexpected_accessory = bool((_ACCESSORY_WORDS & (title_words | file_words)) - set(terms))
        if unexpected_accessory:
            score = max(0, score - 20)
        model_codes = [term for term in terms if len(term) >= 4 and any(c.isdigit() for c in term)]
        if filename and model_codes:
            if not any(code in filename for code in model_codes):
                score = max(0, score - 25)
            elif not unexpected_accessory:
                score = min(95, score + 15)
                suffix = Path(filename).suffix
                score = min(99, score + (4 if suffix in {".step", ".stp", ".iges", ".igs"}
                                         else 2 if suffix == ".3mf" else 0))
        if (model_codes and re.search(r"\b(?:mg90s|sg90|mg995|mg996r|ds3218)\b", query.casefold())
                and not ({"servo", "motor"} & title_words)):
            score = max(0, score - 20)
    identifiers, _ = _query_parts(query)
    if identifiers:
        if all(pattern.search(text) for pattern in identifiers):
            params = rec.get("params") or {}
            if rec.get("source") == "live" and isinstance(params, dict):
                part_number = " ".join(str(params.get(key) or "")
                                       for key in ("sku", "mpn", "part_number"))
                if all(pattern.search(part_number) for pattern in identifiers):
                    score = max(score, 90)
            score = max(50, score)
        else:
            score = min(49, score)
    if (rec.get("source") == "live" and (rec.get("params") or {}).get("kind") == "document"
            and "datasheet" not in terms):
        score = min(60, score)  # a data sheet describes the part; it is not the part
    return score

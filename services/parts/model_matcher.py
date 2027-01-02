"""model_matcher — deterministic product → CAD-model matcher (aicad.match_model/1).

Given a discrete manufactured product that lacks a 3D model, fan out across
CAD-model-yielding source adapters and rank candidates by identity confidence.
The public Printables API remains available even when the compiled browser
backend is absent. There is no LLM inside; the result follows
contracts/sourcing.md §2a.

Pipeline:
  STEP 1 — resolve the product MPN against native standard-hardware tables.
           A hobby servo keeps its exact standard geometry as a fallback while
           still looking for downloadable community CAD.
  STEP 2 — search available CAD model sites, rank exact/strong/weak matches.
           Only exact MPN matches auto-attach; otherwise reverse engineering
           is offered but never auto-started.

Honesty: an adapter needing a human login contributes ZERO matches (it degrades
to an ``ok:false`` login_required response) — counted for coverage, never a
fabricated match. Wrapped per-adapter try/except so one bad site never sinks the
fan-out. Never raises: a contract-shaped ``{ok:false, reason, hint}`` on bad input.
"""
from __future__ import annotations

import os
import queue
import threading
import time
from contextvars import copy_context
from typing import Any


def _normalize_mpn(mpn: str) -> str:
    """Use an ``ok`` core reply's value (defaulting to raw input when absent).

    Other replies or call errors fall back to stripped uppercase input; import
    errors propagate.
    """
    from services.mcp import core_bridge
    from .normalization import core_normalize_mpn

    try:
        reply = core_normalize_mpn(mpn, core_bridge.call)
        if isinstance(reply, dict) and reply.get("ok"):
            return reply.get("normalized", mpn)
    except Exception:  # noqa: BLE001 — offline/degraded: identity normalize
        pass
    return str(mpn).strip().upper()


def _match_part_number(mpn: str) -> dict:
    """The core's standard-hardware lookup (``match_part_number`` RPC), identity only
    (``generate=False``). Core failures propagate to the caller."""
    from services.mcp import core_bridge

    r = core_bridge.call("match_part_number", {"mpn": mpn, "generate": False})
    if isinstance(r, dict) and isinstance(r.get("match"), dict):
        return r["match"]
    return r if isinstance(r, dict) else {}


# CAD-model-yielding sites ONLY (contracts/sourcing.md §2a). Commerce/datasheet
# adapters do not yield importable geometry and are excluded from the fan-out.
# Public: source.py reads this so a record already FROM a CAD-model site keeps its
# direct scrape_import plan instead of round-tripping through find_model.
CAD_MODEL_SITES = {
    "grabcad", "traceparts", "content3d", "3dcontentcentral", "freecadlibrary",
    "printables", "makerworld",
    "ultralibrarian", "componentsearchengine", "snapeda", "cadenas", "mcmaster",
    "misumi", "boschrexroth", "hydraforce", "parker", "maxon", "orientalmotor",
    "anaheimautomation", "thk", "hiwin", "thomson", "igus",
}
_CAD_MODEL_SITES = CAD_MODEL_SITES  # back-compat alias for internal references

# Confidence tier → score (contract §2a). Only `exact` auto-attaches.
_TIER_SCORE = {"exact": 4.0, "strong": 2.0, "weak": 1.0}

# Hit dict fields that may carry a part number.
_PN_FIELDS = ("mpn", "sku", "lcsc", "part_number", "part_no", "manufacturer_part_number")
# Hit dict fields that may carry a brand / manufacturer.
_BRAND_FIELDS = ("brand", "manufacturer", "supplier", "mfr")


def _fail(reason: str, hint: str) -> dict:
    return {"ok": False, "reason": reason, "hint": hint}


def _first_str(d: dict, keys: tuple[str, ...]) -> str:
    for k in keys:
        v = d.get(k)
        if v is not None and str(v).strip():
            return str(v).strip()
    return ""


def _extract_product(product: dict) -> dict:
    """Pull {title, mpn, brand, source_url, part_id} from a PartRecord or plain dict."""
    params = product.get("params") or {}
    title = _first_str(product, ("title", "name", "description")) or _first_str(params, ("title", "name"))
    mpn = _first_str(product, ("mpn", "part_number", "sku", "lcsc")) or \
        _first_str(params, ("mpn", "part_number", "sku", "lcsc"))
    brand = _first_str(product, ("brand", "manufacturer")) or \
        _first_str(params, ("brand", "manufacturer"))
    source_url = _first_str(product, ("source_url", "url")) or _first_str(params, ("source_url", "url"))
    if not source_url:
        pid = str(product.get("part_id") or "")
        if pid.startswith("catalog:") and "::" in pid:
            source_url = pid.split("::", 1)[1]
    return {
        "title": title,
        "mpn": mpn,
        "brand": brand,
        "source_url": source_url,
        "part_id": str(product.get("part_id") or ""),
    }


def _hit_pn(hit: dict) -> str:
    return _first_str(hit, _PN_FIELDS)


def _hit_brand(hit: dict) -> str:
    return _first_str(hit, _BRAND_FIELDS)


def _hit_site(hit: dict) -> str:
    return _first_str(hit, ("site",))


def _hit_part_id(hit: dict) -> str:
    """Deterministic part_id for a hit: catalog:<site>::<url> when a url is present."""
    site = _hit_site(hit)
    url = _first_str(hit, ("url",))
    if site and url:
        return f"catalog:{site}::{url}"
    return f"catalog:{site}::{_hit_pn(hit) or _first_str(hit, ('title',))}"


def _token_overlap(a: str, b: str) -> float:
    ta = {t for t in a.lower().split() if len(t) > 1}
    tb = {t for t in b.lower().split() if len(t) > 1}
    if not ta or not tb:
        return 0.0
    return len(ta & tb) / len(ta)


def _classify(product: dict, hit: dict) -> str | None:
    """Confidence tier for a hit given the product identity, or None to drop it.

    exact  — normalized-MPN equality between product and hit.
    strong — brand match + one part-number is a substring of the other.
    weak   — title-token overlap only (no part-number agreement).
    """
    p_mpn = product["mpn"]
    p_mpn_n = _normalize_mpn(p_mpn) if p_mpn else ""
    h_pn = _hit_pn(hit)
    h_pn_n = _normalize_mpn(h_pn) if h_pn else ""

    if p_mpn_n and h_pn_n and p_mpn_n.upper() == h_pn_n.upper():
        return "exact"

    p_brand = product["brand"].lower()
    h_brand = _hit_brand(hit).lower()
    brand_match = bool(p_brand and h_brand and (p_brand in h_brand or h_brand in p_brand))
    if brand_match and p_mpn_n and h_pn_n:
        a, b = p_mpn_n.upper(), h_pn_n.upper()
        if a in b or b in a:
            return "strong"

    title = _first_str(hit, ("title",))
    if title and _token_overlap(product["title"] or product["mpn"], title) > 0.0:
        return "weak"
    return None


def _cad_adapters() -> list[Any]:
    try:
        from services.browser import adapters as _adapters, driver
        from .gui_rpc import _cef_unavailable
        available = [a for a in _adapters.all_adapters()
                     if getattr(a, "key", None) in _CAD_MODEL_SITES]
        if _cef_unavailable() or not driver.backend_available(driver.headless_backend()):
            available = [a for a in available if a.key == "printables"]
        from .taxonomy import general_model_sites
        general = general_model_sites()
        return sorted(available, key=lambda a: (
            a.key != "printables", general.index(a.key) if a.key in general else len(general), a.key))
    except Exception:  # noqa: BLE001 — no browser stack → RE fallback stands
        return []


#: Sites asked at once, as in the hub's live search: each one renders a page.
_CONCURRENT_SITES = 3


def _search_all(adapters: list[Any], query: str) -> tuple[list[list], list[str]]:
    """Each adapter's hits in order, and the sites that had not answered in time.

    The sites that hold the most models come first, so a slow maker's site costs only itself.
    """
    try:
        budget = float(os.environ.get("CHUDWARE_MATCH_MODEL_BUDGET_S") or 30.0)
    except ValueError:
        budget = 30.0
    deadline = time.monotonic() + budget
    waiting: queue.SimpleQueue = queue.SimpleQueue()
    answers: queue.SimpleQueue = queue.SimpleQueue()
    for item in enumerate(adapters):
        waiting.put(item)

    def work() -> None:
        while time.monotonic() < deadline:
            try:
                index, adapter = waiting.get_nowait()
            except queue.Empty:
                return
            try:
                hits = adapter.search(query)
            except Exception:  # noqa: BLE001 — one bad adapter never sinks the fan-out
                hits = []
            answers.put((index, hits if isinstance(hits, list) else []))

    for _ in range(min(_CONCURRENT_SITES, len(adapters))):
        threading.Thread(target=copy_context().run, args=(work,), name="match-model", daemon=True).start()
    found: dict[int, list] = {}
    while len(found) < len(adapters):
        try:
            index, hits = answers.get(timeout=max(0.0, deadline - time.monotonic()))
        except queue.Empty:
            break
        found[index] = hits
    return ([found.get(index, []) for index in range(len(adapters))],
            [str(getattr(adapter, "key", "")) for index, adapter in enumerate(adapters) if index not in found])


def _relevance(product: dict, hit: dict) -> int:
    """How well a hit's own title names the product, to order hits of one tier."""
    from .search_relevance import live_relevant, score_record
    record = {"part_id": _hit_part_id(hit), "title": _first_str(hit, ("title",)), "domain": "catalog",
              "source": "live", "params": {"site": _hit_site(hit)}}
    query = " ".join(filter(None, (product["mpn"], product["title"])))
    return score_record(record, query) + (100 if live_relevant(record, product["mpn"] or query) else 0)


def _standard_match(product: dict) -> dict | None:
    """STEP 1: resolve the product MPN against the core's standard-hardware tables.

    A hit IS the answer — an ``exact``/``attach:true`` match whose artifact_plan
    builds the part parametrically (make_standard_part for a fastener/bearing
    family, else part_place). Lookup only, never a core build. ``None`` when the
    MPN does not resolve or the core is unavailable.
    """
    mpn = product["mpn"]
    if not mpn:
        return None
    try:
        res = _match_part_number(mpn)
    except Exception:  # noqa: BLE001
        return None
    if not res or not res.get("matched"):
        return None
    family = res.get("family")
    if family:
        plan = {"how": "make_standard_part", "family": str(family),
                "size": str(res.get("size") or ""), "query": mpn}
    else:
        plan = {"how": "part_place", "query": mpn}
    return {
        "part_id": res.get("catalog_id") or f"standard:{_normalize_mpn(mpn)}",
        "title": res.get("standard_name") or res.get("description") or product["title"] or mpn,
        "site": "standard_hardware",
        "mpn": _normalize_mpn(mpn),
        "confidence": "exact",
        "score": _TIER_SCORE["exact"],
        "attach": True,
        "artifact_plan": plan,
    }


def match_model(product: dict, *, limit: int = 8) -> dict:
    """Match a product to a CAD-repo model. Contract-shaped (contracts/sourcing.md §2a).

    ``product`` is a PartRecord (from ``part_get``) or a plain
    ``{title, mpn?, brand?, source_url?, part_id?}``. Returns
    ``{ok, product, matches, best, fallback, coverage}``. Deterministic — no LLM,
    no randomness. Never raises: an ``{ok:false, reason, hint}`` on bad input.
    """
    if not isinstance(product, dict):
        return _fail("product must be a record or {title, mpn?, brand?}",
                     "Pass a PartRecord or a dict with at least a title or mpn.")
    prod = _extract_product(product)
    if not prod["title"] and not prod["mpn"]:
        return _fail("product needs a title or mpn to match",
                     "Provide at least a product title or a manufacturer part number.")

    limit = max(1, min(int(limit or 8), 50))
    prod_out = {"title": prod["title"], "mpn": prod["mpn"], "brand": prod["brand"]}

    # Standard hobby-servo geometry is a dependable local fallback, but do not
    # hide downloadable vendor/community CAD from MG90S sourcing requests.
    std = _standard_match(prod)
    if std is not None and std.get("artifact_plan", {}).get("family") != "hobby_servo":
        return {
            "ok": True,
            "product": prod_out,
            "matches": [std],
            "best": std,
            "fallback": None,  # an exact match exists → no RE fallback
            "coverage": {"sites_searched": 0, "raw_hits": 0},
        }

    # STEP 2 — fan out across CAD-model adapters.
    query = prod["mpn"] or (f"{prod['brand']} {prod['title']}".strip())
    matches: list[dict] = [std] if std is not None else []
    relevance: dict[str, int] = {}
    raw_hits = 0
    adapters = _cad_adapters()
    answers, timed_out = _search_all(adapters, query)
    for adapter, hits in zip(adapters, answers):
        site = getattr(adapter, "key", "")
        for hit in hits:
            if not isinstance(hit, dict):
                continue
            # A login-required / degrade response is not a hit: skip (counted for
            # coverage via sites_searched), never a fabricated match.
            if hit.get("ok") is False:
                continue
            raw_hits += 1
            tier = _classify(prod, hit)
            if tier is None:
                continue
            pid = _hit_part_id(hit)
            hsite = _hit_site(hit) or site
            q = prod["mpn"] or _first_str(hit, ("title",)) or prod["title"]
            url = _first_str(hit, ("url",))
            relevance[pid] = _relevance(prod, hit)
            matches.append({
                "part_id": pid,
                "title": _first_str(hit, ("title",)),
                "site": hsite,
                "mpn": _normalize_mpn(_hit_pn(hit)) if _hit_pn(hit) else "",
                "confidence": tier,
                "score": _TIER_SCORE[tier],
                "attach": tier == "exact",
                "artifact_plan": {"how": "scrape_import", "site": hsite, "query": q,
                                  **({"url": url} if url else {})},
            })

    # Deterministic: confidence, then how well the title names the product, then part_id.
    matches.sort(key=lambda m: (-m["score"], -relevance.get(m["part_id"], 0), m["part_id"]))

    has_exact = any(m["confidence"] == "exact" for m in matches)
    best = matches[0] if matches else None

    fallback = None
    if not has_exact:
        fallback = {
            "how": "reverse_engineer",
            "reason": "no exact match" if matches else "no repo match",
            "seed": {
                "title": prod["title"],
                "mpn": prod["mpn"],
                "brand": prod["brand"],
                "source_url": prod["source_url"],
                "images": [],       # filled by product_media.harvest_product_media
                "documents": [],    # filled by product_media.harvest_product_media
            },
        }

    return {
        "ok": True,
        "product": prod_out,
        "matches": matches[:limit],
        "best": best,
        "fallback": fallback,
        "coverage": {"sites_searched": len(adapters), "raw_hits": raw_hits,
                     **({"timed_out": timed_out} if timed_out else {})},
    }

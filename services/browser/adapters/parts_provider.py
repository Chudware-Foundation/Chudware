"""services/browser/adapters/parts_provider.py — CatalogProvider wrapper.

Presents a :class:`services.browser.adapters.SourceAdapter` (search/
acquire) as a ``services.parts.hub`` ``CatalogProvider``
(``contracts/parts.md`` §3): live-search-only (``count``/``iter_records``
raise ``NotImplementedError``), domain
``"catalog"`` — the seam ``contracts/parts.md`` §6.3 reserved for "paid
catalog providers" (TraceParts/Werk24). This is the user-authenticated
browser-session mechanism for the same catalogs instead of a paid API; both
can coexist behind the same ``CatalogProvider`` protocol.

Anonymous searches are allowed; sources that require credentials, a sign-in,
or human action return their structured failure. Search preserves the hit for
later explicit acquisition rather than downloading a model while browsing.
"""
from __future__ import annotations

from collections import OrderedDict
from datetime import datetime, timezone
from typing import Iterator

from services.browser import session as _session
from services.browser.cad_validate import classify_artifact, extract_cad

from . import SourceAdapter, abs_url, fail, make_hit, model_selection_question, source_failure
from ._retail import _price, _stock

#: Search hits retained per site for a later get(); a miss still resolves by URL.
_HIT_CACHE_MAX = 1024


def _oldest(*stamps) -> str | None:
    """The oldest ISO-8601 instant given, so a price never looks newer than its page."""
    dated = []
    for stamp in stamps:
        try:
            when = datetime.fromisoformat(str(stamp).replace("Z", "+00:00"))
        except ValueError:
            continue
        dated.append((when if when.tzinfo else when.replace(tzinfo=timezone.utc), stamp))
    return min(dated)[1] if dated else None


class BrowserCatalogAdapter:
    """``CatalogProvider`` wrapping one ``SourceAdapter`` instance.

    ``part_id`` scheme: ``"catalog:<site>::<url>"``. Colons inside a
    ``catalog_id`` are allowed per ``contracts/parts.md`` §0 (split on the
    FIRST colon only) so ``catalog_id`` is simply ``"<site>::<url>"``.

    The newest search results are cached in-memory (``part_id`` -> the adapter's result
    stub) so a subsequent :meth:`get` in the same process can re-run
    ``acquire()`` without re-searching. A ``get`` for a ``part_id`` from a
    prior process or an evicted hit (cache miss) still works — the URL is recovered from the
    ``part_id`` itself, just with an empty ``title`` until acquired.
    """

    domain = "catalog"

    def __init__(self, source_adapter: SourceAdapter):
        self._adapter = source_adapter
        self._site = source_adapter.key
        #: Public vendor site key (e.g. "digikey", "mcmaster") — lets the hub
        #: restrict a routed search to only the vendors that fit a category
        #: without reaching into a private attribute.
        self.site = source_adapter.key
        self.provider_id = f"browser_{self._site}"
        self._cache: OrderedDict[str, dict] = OrderedDict()

    def _part_id(self, result: dict) -> str:
        return f"catalog:{self._site}::{result.get('url', '')}"

    def _params_from_hit(self, hit: dict) -> dict:
        params: dict = {"site": self._site, "url": hit.get("url", "")}
        model = hit.get("model") if isinstance(hit.get("model"), dict) else {}
        values = {
            "sku": hit.get("sku"),
            "ship_from_country": hit.get("ship_from_country"),
            "ship_from_source": hit.get("ship_from_source"),
            "part_number": hit.get("part_number"),
            "mpn": hit.get("mpn"),
            "manufacturer": hit.get("manufacturer") or hit.get("brand"),
            "stock": _stock(hit.get("stock")),
            "material": hit.get("material"),
            "kind": hit.get("kind"),
            "lists_parts": hit.get("lists_parts") or None,  # searching its address lists the parts in it
            "description": hit.get("description"),
            "model_formats": hit.get("model_formats") or model.get("formats"),
            "model_available": hit.get("model_available", model.get("available")),
            "datasheet_url": abs_url(hit.get("url", ""), hit.get("datasheet_url") or hit.get("datasheet")),
            "license": hit.get("license"),
        }
        thumb = hit.get("thumbnail") or hit.get("image_url") or hit.get("image")
        if isinstance(thumb, str):
            values["thumbnail"] = make_hit(self._site, title="", url=hit.get("url", ""),
                                            thumbnail=thumb)["thumbnail"]
        params.update({key: value for key, value in values.items()
                       if value is not None and value != "" and value != []})
        return params

    def _sourcing_from_hit(self, hit: dict) -> list[dict]:
        basis = hit.get("price_basis")
        listed = _price(hit.get("listed_price"))
        # A figure whose basis the page does not state is shown, never multiplied.
        price = None if basis == "unknown" else _price(hit.get("price"))
        if price is None and not hit.get("price_breaks") and listed is None:
            return []
        row = {"vendor": getattr(self._adapter, "label", None) or self._site.replace("_", " ").title(),
               "price": price, "currency": hit.get("currency") or "", "stock": _stock(hit.get("stock")),
               "url": hit.get("url", "")}
        for key in ("price_breaks", "moq", "supplier", "offer_url", "fetched_ts"):
            if hit.get(key) is not None:
                row[key] = hit[key]
        if basis in ("unit", "pack", "unknown") and listed is not None:
            row.update(price_basis=basis, listed_price=listed)
            if basis == "pack":
                row.update(pack_qty=hit.get("pack_qty"), pack_price=_price(hit.get("pack_price")))
        if row.get("price_breaks") or row.get("moq"):
            from services.parts.pricing import catalog_price
            offer = catalog_price({"sourcing": [row]})
            row.update(price=offer["price"], price_breaks=offer["price_breaks"])
        return [row]

    def record_from_hit(self, hit: dict) -> dict:
        """Convert a hit to a PartRecord, retaining it for later acquisition."""
        if hit.get("ok") is False:
            return source_failure(self._site, "search", hit, url=hit.get("url"))
        part_id = self._part_id(hit)
        self._cache.pop(part_id, None)  # re-insert as newest
        self._cache[part_id] = hit
        if len(self._cache) > _HIT_CACHE_MAX:
            self._cache.popitem(last=False)
        return {
            "part_id": part_id, "domain": self.domain, "title": hit.get("title", ""),
            "standard": None, "designation": None, "params": self._params_from_hit(hit),
            "geometry_ref": None, "sourcing": self._sourcing_from_hit(hit),
            "provenance": f"{self._site} search result via the user's own browser session "
                          f"(not yet downloaded — acquire explicitly when needed)",
            "license": hit.get("license") or "user-supplied", "source": "live",
        }

    def search(self, query: str, *, domain: str | list[str] | None = None,
               filters: dict | None = None) -> list[dict]:
        if domain and (self.domain not in domain if not isinstance(domain, str)
                       else domain != self.domain):
            return []
        with _session.fetch_times() as times:
            hits = self._adapter.search(query)
        # A page cache can serve a search page hours old; date each price by its page.
        return [self.record_from_hit(hit if hit.get("ok") is False or not times else
                                     {**hit, "fetched_ts": _oldest(hit.get("fetched_ts"), *times)})
                for hit in hits]

    def get(self, part_id: str) -> dict | None:
        prefix = f"catalog:{self._site}::"
        if not part_id.startswith(prefix):
            return None
        result = self._cache.get(part_id)
        if result is None:
            result = {"title": "", "url": part_id[len(prefix):], "site": self._site}
        with _session.fetch_times() as times:
            outcome = self._adapter.acquire(result)
        if not outcome.get("ok"):
            enriched = source_failure(self._site, "acquire", outcome, url=result.get("url"))
            enriched.setdefault("part_id", part_id)
            enriched.setdefault("source_url", result.get("url", ""))
            enriched.setdefault("title", result.get("title", ""))
            return enriched
        params = self._params_from_hit(result)
        params["fetched_ts"] = outcome.get("fetched_ts")
        if isinstance(outcome.get("params"), dict):
            params.update({key: value for key, value in outcome["params"].items() if value is not None})
        envelope_keys = {"ok", "source_url", "fetched_ts", "session_profile_used", "license_note",
                         "artifact_path", "title", "params"}
        for key, value in outcome.items():
            if key not in envelope_keys and value is not None:
                params[key] = value
        artifact = outcome.get("artifact_path")
        geometry_ref = None
        if artifact:
            selected_format = outcome.get("format")
            if selected_format == "zip":
                selected_format = None
            selected_member = outcome.get("member") if str(artifact).lower().endswith(".zip") else None
            classified = classify_artifact(artifact, outcome.get("artifact_kind"),
                                           requested_format=selected_format, requested_member=selected_member)
            if classified.get("candidates"):
                candidates = classified["candidates"]
                url = result.get("url") or ""
                return {**fail(self._site, "acquire", "unsupported", classified["reason"], url=url,
                               ask_user=model_selection_question(self._site, url, candidates)),
                        "part_id": part_id, "artifact_path": str(artifact), "candidates": candidates,
                        "selection_field": "archive_member"}
            if not classified["ok"]:
                return {**fail(self._site, "acquire", "unsupported",
                               classified["reason"], url=result.get("url")),
                        "part_id": part_id, "artifact_path": str(artifact)}
            params["artifact_kind"] = classified["artifact_kind"]
            params["format"] = classified["format"]
            if classified["artifact_kind"] == "cad" and classified.get("cad_validated", True):
                extracted = extract_cad(artifact, requested_format=selected_format,
                                        requested_member=selected_member)
                if not extracted["ok"]:
                    candidates = extracted.get("candidates") or []
                    url = result.get("url") or ""
                    return {**fail(self._site, "acquire", "unsupported", extracted["reason"], url=url,
                                   ask_user=model_selection_question(self._site, url, candidates) if candidates else None),
                            "part_id": part_id, "artifact_path": str(artifact), "candidates": candidates,
                            **({"selection_field": "archive_member"} if candidates else {})}
                if extracted["format"] == "fcstd":
                    params["artifact_path"] = extracted["artifact_path"]
                    params["import_supported"] = False
                    params["artifact_notice"] = "FreeCAD documents cannot currently be imported natively."
                else:
                    geometry_ref = {"kind": "import_file", "path": extracted["artifact_path"]}
                if extracted.get("archive_path"):
                    params["archive_path"] = extracted["archive_path"]
            elif classified["artifact_kind"] == "cad":
                params["artifact_path"] = str(artifact)
                params["cad_validated"] = False
            elif classified["artifact_kind"] == "document":
                params["datasheet_path"] = str(artifact)
            else:
                params["artifact_path"] = str(artifact)
        sourcing_hit = {**result, **{key: value for key, value in outcome.items() if value is not None}}
        if outcome.get("price") is not None or outcome.get("listed_price") is not None:
            sourcing_hit["fetched_ts"] = _oldest(outcome.get("fetched_ts"), *times)
        else:  # The price, if any, is still the one read from the search page.
            sourcing_hit["fetched_ts"] = result.get("fetched_ts")
        return {
            "part_id": part_id, "domain": self.domain,
            "title": result.get("title") or outcome.get("title") or "",
            "standard": None, "designation": None, "params": params,
            "geometry_ref": geometry_ref, "sourcing": self._sourcing_from_hit(sourcing_hit),
            "provenance": f"Acquired via {self._site} under the user's own browser session "
                          f"({outcome.get('source_url', result.get('url', ''))}, "
                          f"fetched {outcome.get('fetched_ts', '')})",
            "license": result.get("license") or "user-supplied",
            "license_note": outcome.get("license_note", ""), "source": "live",
        }

    def count(self) -> int:
        raise NotImplementedError(f"{self.provider_id} is a live-search-only provider")

    def iter_records(self) -> Iterator[dict]:
        raise NotImplementedError(f"{self.provider_id} is a live-search-only provider")

"""CatalogProvider for the watched local parts library (vendor_parts index).

Federates STEP/STEP+/IGES/BREP/STL/SCAD files registered via
``services.parts.parts_library.scan_library_folder`` /
``services.parts.vendor_parts.register_local_cad`` into the PartsHub FTS index
so ``part_search`` finds them by title/part-number and ``part_place`` imports
them as editable docs via ``geometry_ref.kind = "import_file"``.

Indexable (``iter_records`` yields every registered CAD file that still exists
on disk). Removal/replace of a file drops it from the next rebuild; callers that
mutate the vendor_parts index should call ``services.parts.rebuild_index()`` afterwards.
"""
from __future__ import annotations

from pathlib import Path
from typing import Iterator


class LocalLibraryAdapter:
    """Indexable CatalogProvider wrapping the vendor_parts on-disk index."""

    domain: str = "library"
    provider_id: str = "local_library"

    def search(self, query: str, *,
               domain: str | None = None,
               filters: dict | None = None) -> list[dict]:
        """Direct search fallback (index is the primary path)."""
        # Manifest records retain their original domain.
        norm = (query or "").strip().lower()
        if not norm:
            return [rec for rec in self.iter_records()
                    if not domain or rec.get("domain") == domain]
        hits: list[dict] = []
        for rec in self.iter_records():
            if domain and rec.get("domain") != domain:
                continue
            hay = " ".join([
                str(rec.get("title", "")),
                str(rec.get("designation", "")),
                str(rec.get("standard", "")),
                str(rec.get("description", "")),
                " ".join(str(v) for v in rec.get("aliases") or []),
                " ".join(str(v) for v in (rec.get("params") or {}).values()),
            ]).lower()
            if norm in hay:
                hits.append(rec)
        return hits

    def get(self, part_id: str) -> dict | None:
        if not part_id:
            return None
        for rec in self.iter_records():
            if rec.get("part_id") == part_id:
                return rec
        return None

    def count(self) -> int:
        return sum(1 for _ in self.iter_records())

    def iter_records(self) -> Iterator[dict]:
        """Yield one PartRecord per vendor_parts entry with an on-disk CAD file."""
        try:
            from services.parts import vendor_parts  # noqa: PLC0415
        except Exception:  # noqa: BLE001
            return
        try:
            rows = vendor_parts.list_parts()
        except Exception:  # noqa: BLE001
            return
        for row in rows:
            rec = _vendor_row_to_record(row)
            if rec is not None:
                yield rec


def _vendor_row_to_record(row: dict) -> dict | None:
    """Map a vendor_parts index row onto a PartRecord (import_file geometry)."""
    if not isinstance(row, dict):
        return None
    stored = row.get("part_record")
    if isinstance(stored, dict):
        rec = dict(stored)
        artifact = rec.get("artifact")
        if artifact:
            # The resolver re-verifies this file before returning it for placement.
            path = str(row.get("cad_path") or "")
            rec["geometry_ref"] = ({"kind": "import_file", "path": path}
                                   if path and Path(path).is_file() else None)
        return rec
    cad_path = str(row.get("cad_path") or "").strip()
    try:
        if cad_path and not Path(cad_path).is_file():
            cad_path = ""  # removed/replaced → drop from indexable set
    except OSError:
        cad_path = ""
    saved = bool(row.get("saved"))
    if not cad_path and not saved:
        return None  # the user's own saved parts stay, with only their link

    supplier = str(row.get("supplier") or "library")
    part_number = str(row.get("part_number") or Path(cad_path).stem)
    description = str(row.get("description") or part_number)
    key = str(row.get("key") or f"{supplier}::{part_number}")
    # Prefer the registry key so part_id stays stable across re-scans.
    part_id = f"library:{key}"

    params = dict(row.get("specs") or {})
    if row.get("unit_price") is not None:
        params.setdefault("price", row["unit_price"])
        if str(row.get("currency") or "").upper() == "USD":
            params.setdefault("price_usd", row["unit_price"])
    if row.get("currency"):
        params.setdefault("currency", row["currency"])
    if supplier.lower() != "library":
        params.setdefault("supplier", supplier)
    params.setdefault("part_number", part_number)
    if row.get("product_url"):
        params.setdefault("product_url", row["product_url"])
    if row.get("cad_format"):
        params.setdefault("cad_format", row["cad_format"])

    if row.get("image_url"):
        params.setdefault("image_url", row["image_url"])

    sourcing: list[dict] = []
    if row.get("unit_price") is not None or row.get("stock") is not None or row.get("price_breaks"):
        src_row: dict = {"vendor": supplier}
        for field in ("price_breaks", "moq", "fetched_ts", "currency", "unit_price"):
            if row.get(field) is not None:
                src_row[field] = row[field]
        if row.get("unit_price") is not None:
            src_row["price"] = row["unit_price"]
            src_row["currency"] = row.get("currency") or ""
        if row.get("stock") is not None:
            src_row["stock"] = row["stock"]
        sourcing.append(src_row)

    label = description.strip()
    if not label or "\n" in label or len(label) > 100:
        title = part_number
    elif part_number.casefold() in label.casefold():
        title = label
    else:
        title = f"{label} ({part_number})"
    record = {
        "part_id": part_id,
        "domain": "library",
        "title": title,
        "family": str(row.get("family") or params.get("family") or ""),
        "description": description,
        "standard": supplier,
        "designation": part_number,
        "params": params,
        "geometry_ref": {"kind": "import_file", "path": cad_path} if cad_path else None,
        "sourcing": sourcing,
        "provenance": (
            f"Watched local parts library ({supplier} {part_number}); "
            f"source={row.get('source') or 'library'}; cad_path={cad_path}"
        ),
        "license": "user",
        "source": "local",
    }
    if saved:
        record["saved"] = {
            "name": str(row.get("description") or ""),
            "supplier": "" if supplier == "library" else supplier,
            "part_number": part_number,
            "notes": str(row.get("notes") or ""),
            "from_folder": row.get("source") == "library",
        }
        record["provenance"] = f"Saved by the user ({supplier} {part_number})"
    return record


__all__ = ["LocalLibraryAdapter"]

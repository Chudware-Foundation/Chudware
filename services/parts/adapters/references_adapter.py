"""Offline metadata for standards and local prints. See contracts/parts.md §12."""
from __future__ import annotations

import os
from pathlib import Path
import re
import stat

from services import paths

# DLA ASSIST record IDs stay stable across revisions. Do not persist transient PDF URLs.
_DLA = (
    ("MIL-STD-100", 72837, "Engineering drawing practices (canceled, see ASME Y14.100)"),
    ("MIL-STD-129", 35520, "Shipping and storage markings"),
    ("MIL-STD-130", 35521, "Identification marking and machine-readable labels"),
    ("MIL-STD-202", 35612, "Electronic and electrical component testing"),
    ("MIL-STD-461", 35789, "Electromagnetic interference control (EMI, EMC)"),
    ("MIL-STD-810", 35978, "Environmental engineering and laboratory testing"),
    ("MIL-STD-889", 36032, "Galvanic compatibility of conductive materials"),
    ("MIL-STD-1916", 120287, "Product acceptance and quality inspection"),
    ("MIL-STD-2073", 37232, "Packaging practices"),
    ("MIL-STD-31000", 276980, "Technical data packages (TDP)"),
    ("MIL-HDBK-780", 54095, "Standard microcircuit drawings (SMD)"),
)
_ASME = "https://www.asme.org/codes-standards/"
_PUBLISHERS = (
    ("ASME Y14.5", "Dimensioning and tolerancing (GD&T)", _ASME + "y14-standards"),
    ("ASME Y14.100", "Engineering drawing practices",
     _ASME + "find-codes-standards/y14-100-engineering-drawing-practices"),
    ("ISO 128-1:2020", "Technical drawings and product documentation",
     "https://www.iso.org/standard/65296.html"),
)


def _linked(path: Path) -> bool:
    """A symlink or a Windows junction. Path.is_junction needs Python 3.12, and the
    stat module only defines the reparse tags on Windows."""
    try:
        tag = getattr(os.lstat(path), "st_reparse_tag", 0)
    except OSError:
        return False
    return path.is_symlink() or (os.name == "nt" and tag == stat.IO_REPARSE_TAG_MOUNT_POINT)


def _record(category, identifier, title, source, *, local=False):
    aliases = [re.sub(r"[^a-zA-Z0-9]", "", identifier)]
    if identifier.startswith("MIL-STD-"):
        aliases.append(identifier.replace("MIL-STD-", "MIL STD "))
    return {"part_id": f"reference:{category}:{identifier}", "domain": "reference",
            "title": title, "designation": identifier, "standard": None,
            "aliases": aliases,
            "params": {"kind": "document", "reference_category": category, "datasheet_url": source},
            "geometry_ref": None, "sourcing": [], "source": "local",
            "license": "user-supplied" if local else "Publisher terms apply",
            "provenance": "Local file name" if local else "Publisher index. Verify status and required edition."}


def matches_reference(record: dict, query: str, category: str) -> bool:
    """Prevent relaxed FTS matches on MIL/STD alone from implying a code match."""
    if category.startswith("references.") and (record.get("params") or {}).get(
            "reference_category") != category.split(".", 1)[1]:
        return False
    code = re.fullmatch(r"(?:MIL[- ]?(?:STD|HDBK)[- ]?\d+|(?:ASME\s*)?Y14\.\d+|ISO\s*\d+(?:-\d+)?)",
                        query.strip(), re.I)
    if not code:
        return True
    target = re.sub(r"[\s-]", "", query).upper()
    designation = re.sub(r"[\s-]", "", record.get("designation") or "").upper()
    if target.startswith("Y14."):
        target = "ASME" + target
    return designation.split(":")[0] == target or bool(
        re.search(r"(?<![A-Z0-9])" + re.escape(target) + r"(?![\d.])", designation))


class ReferencesAdapter:
    provider_id = "engineering_references"
    domain = "reference"

    def iter_records(self):
        for code, key, title in _DLA:
            yield _record("mil", code, f"{code} — {title}",
                          f"https://quicksearch.dla.mil/qsDocDetails.aspx?ident_number={key}")
        for code, title, url in _PUBLISHERS:
            yield _record("standards", code, f"{code} — {title}", url)
        from services.agent.request_context import in_cell
        if in_cell():
            # A shared worker must never enumerate desktop documents.
            return
        root = Path(paths.PARTS_LIBRARY) / "References"
        if not root.is_dir() or _linked(root):
            return
        # Index only explicitly filed documents. Never extract or upload their contents.
        for folder, dirs, files in os.walk(root):
            current = Path(folder)
            dirs[:] = [d for d in dirs if not _linked(current / d)]
            for name in files:
                path = current / name
                relative = path.relative_to(root)
                if (path.suffix.lower() not in {".pdf", ".dwg", ".dxf"}
                        or path.is_symlink() or not path.is_file()):
                    continue
                category = {"drawings": "drawings", "standards": "standards",
                            "mil": "mil"}.get(relative.parts[0].casefold())
                if category:
                    yield _record(category, relative.as_posix(), path.stem.replace("_", " "),
                                  str(path), local=True)

    def get(self, part_id):
        if part_id.startswith("reference:"):
            return next((row for row in self.iter_records() if row["part_id"] == part_id), None)
        return None

    def count(self):
        return sum(1 for _ in self.iter_records())

    def search(self, query, *, domain=None, filters=None):
        if domain and self.domain not in ([domain] if isinstance(domain, str) else domain):
            return []
        return [row for row in self.iter_records()
                if query.casefold() in (row["title"] + " " + row["designation"]).casefold()]

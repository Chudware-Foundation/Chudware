"""services.plm.whereused — the derived where-used index.

Where-used is **derived, never stored** (contract §4): given the manifest and
the project's canonical documents, walk every consumer edge —

* **assemblies** consume parts/sub-assemblies via ``components[].source.path``
  (doc_schema §6; the ``{path}``/``{doc_id}`` object form is handled too),
* **drawings** consume their projected source via the top-level ``source``
  string (doc_schema §8 — a doc id or a path),
* **CAM jobs / other doc kinds** consume via the same ``source`` convention
  or an explicit ``part``/``source_doc`` reference when present.

Matching is by item **path** (exact or basename-sans-suffix) or **doc uuid**,
so live-session ids and at-rest paths both resolve.

Powers the stale-ref flags (``assist.stale_refs``) and the Project Hub
explorer. The dedicated MCP tool surface ships thin here and
grows into the Hub.
"""
from __future__ import annotations

import json
import posixpath
from functools import cached_property
from typing import Any

from services.plm import manifest as manifest_mod
from services.plm import snapshot


def build_index(m: dict[str, Any],
                docs_by_item: dict[str, dict[str, Any]]) -> dict[str, list[dict[str, Any]]]:
    """Build ``{item_id: [consumer records]}`` for every item in the project.

    A consumer record::

        {"item_id": <consumer>, "kind": "assembly"|"drawing"|"cam"|…,
         "path": <consumer path>, "via": "component"|"source", "count": N}

    ``count`` is the number of references (component instances for
    assemblies; 1 for source-style references).
    """
    index: dict[str, list[dict[str, Any]]] = {it["item_id"]: [] for it in m["items"]}
    refs = _RefIndex(m)

    for consumer in m["items"]:
        doc = docs_by_item.get(consumer["item_id"])
        if not isinstance(doc, dict):
            continue
        # component edges (assemblies)
        counts: dict[str, int] = {}
        for comp in doc.get("components", []) or []:
            target = _resolve_ref(refs, _component_ref(comp), consumer["path"],
                                  _component_project_path(comp))
            if target is not None and target["item_id"] != consumer["item_id"]:
                counts[target["item_id"]] = counts.get(target["item_id"], 0) + 1
        for tid, n in counts.items():
            index.setdefault(tid, []).append(_record(consumer, "component", n))
        # source edges (drawings, CAM jobs, any doc pointing at one source)
        for key in ("source", "source_doc", "part"):
            ref = doc.get(key)
            if isinstance(ref, dict):
                ref = ref.get("path") or ref.get("doc_id")
            if isinstance(ref, str) and ref:
                target = _resolve_ref(refs, ref, consumer["path"])
                if target is not None and target["item_id"] != consumer["item_id"]:
                    index.setdefault(target["item_id"], []).append(
                        _record(consumer, "source", 1))
                break  # one source reference per document
    return index


def where_used(m: dict[str, Any], docs_by_item: dict[str, dict[str, Any]],
               item_id: str, *, transitive: bool = False) -> list[dict[str, Any]]:
    """Answer "who consumes this item?" — direct consumers, or the whole
    upward closure with ``transitive=True`` (each record then carries
    ``"level"``: 1 = direct, 2 = consumer-of-consumer, …)."""
    if manifest_mod.find_item(m, item_id) is None:
        raise KeyError(item_id)
    index = build_index(m, docs_by_item)
    direct = [dict(r, level=1) for r in index.get(item_id, [])]
    if not transitive:
        return direct
    out: list[dict[str, Any]] = []
    seen: set[str] = {item_id}
    frontier = direct
    level = 1
    while frontier:
        nxt: list[dict[str, Any]] = []
        for rec in frontier:
            if rec["item_id"] in seen:
                continue
            seen.add(rec["item_id"])
            out.append(rec)
            for up in index.get(rec["item_id"], []):
                nxt.append(dict(up, level=level + 1))
        frontier = nxt
        level += 1
    return out


def docs_at_head(vault: Any) -> dict[str, dict[str, Any]]:
    """Load every item's canonical document from the newest history entry."""
    head = vault._bind.head_commit()
    if head is None:
        return {}
    tree = vault._bind.read_tree(head)
    out: dict[str, dict[str, Any]] = {}
    for it in vault.manifest()["items"]:
        raw = tree.get(snapshot.item_prefix(it["item_id"]) + "document.json")
        if raw is not None:
            try:
                out[it["item_id"]] = json.loads(raw.decode("utf-8"))
            except Exception:
                continue
    return out


# ---------------------------------------------------------------------------
# reference resolution
# ---------------------------------------------------------------------------

def _component_ref(comp: dict[str, Any]) -> str:
    src = comp.get("source")
    if isinstance(src, dict):
        return str(src.get("path") or src.get("embedded") or "")
    if isinstance(src, str):
        return src
    return str(comp.get("ref") or "")  # tolerate legacy/test fixtures


def _component_project_path(comp: dict[str, Any]) -> str:
    """The component's path relative to the project folder, when the assembly stored one
    (contracts/doc_ops.md §45)."""
    src = comp.get("source")
    return str(src.get("project_path") or "") if isinstance(src, dict) else ""


def _portable(path: str) -> str:
    """A stored reference with '/' separators, as any OS may have written it."""
    out = path.replace("\\", "/")
    while out.startswith("./"):
        out = out[2:]
    return out


def _is_absolute(path: str) -> bool:
    return path.startswith("/") or (len(path) > 1 and path[1] == ":" and path[0].isalpha())


class _RefIndex:
    """Per-build lookups. Exact paths need none of the fallback indexes."""

    def __init__(self, m: dict[str, Any]):
        self.items = m["items"]
        self._remaining = iter(self.items)
        self._paths: dict[str, dict[str, Any]] = {}

    def exact(self, path: str) -> dict[str, Any] | None:
        # Stop at the first hit for sparse projects. Later requests resume the
        # same scan, keeping the first occurrence of each path along the way.
        if path in self._paths:
            return self._paths[path]
        for it in self._remaining:
            self._paths.setdefault(it["path"], it)
            if it["path"] == path:
                return it
        return None

    @cached_property
    def uuids(self) -> dict[str, dict[str, Any]]:
        return {it["doc_uuid"]: it for it in reversed(self.items)
                if isinstance(it.get("doc_uuid"), str)}

    @cached_property
    def folded(self) -> dict[str, list[int]]:
        paths: dict[str, list[int]] = {}
        for i, it in enumerate(self.items):
            paths.setdefault(it["path"].lower(), []).append(i)
        return paths

    @cached_property
    def folded_lengths(self) -> set[int]:
        return {len(path) for path in self.folded}

    @cached_property
    def stems(self) -> dict[str, int]:
        first: dict[str, int] = {}
        for i, it in enumerate(self.items):
            first.setdefault(_stem(it["path"]), i)
        return first


def _resolve_ref(refs: _RefIndex, ref: str, consumer_path: str | None = None,
                 project_path: str = "") -> dict[str, Any] | None:
    """Resolve a path / doc-uuid / bare-name reference to a manifest item.

    Manifest paths are relative to the project folder. A component path is relative to the
    consuming assembly's folder (``consumer_path``), in either OS's spelling; its
    ``project_path``, when stored, is tried first. An absolute path from another computer
    matches the item whose path is its longest tail."""
    if not ref and not project_path:
        return None
    items = refs.items
    candidates: list[str] = []
    if project_path:
        candidates.append(posixpath.normpath(_portable(project_path)))
    norm = _portable(ref) if ref else ""
    if norm and consumer_path and not _is_absolute(norm):
        candidates.append(posixpath.normpath(
            posixpath.join(posixpath.dirname(_portable(consumer_path)), norm)))
    if norm:
        candidates.append(norm)
    for wanted in candidates:
        exact = refs.exact(wanted)
        if exact is not None:
            return exact
        folded = refs.folded.get(wanted.lower(), ())
        if len(folded) == 1:
            return items[folded[0]]
    if ref and ref in refs.uuids:
        return refs.uuids[ref]
    if norm and _is_absolute(norm):
        # Skip impossible lengths before copying suffixes of deep paths.
        path = norm.lower()
        starts = (len(path) - n for n in refs.folded_lengths)
        tails = (i for start in starts if start > 0 and path[start - 1] == "/"
                 for i in refs.folded.get(path[start:], ()))
        # Compare original lengths and break ties in manifest order.
        match = max(tails, key=lambda i: (len(items[i]["path"]), -i), default=None)
        if match is not None:
            return items[match]
    # A dotted bare name may itself be a stem. Both spellings compete in manifest order.
    names = (ref, _stem(norm)) if norm else (ref,)
    match = min((refs.stems[name] for name in names if name in refs.stems), default=None)
    return items[match] if match is not None else None


def _stem(path: str) -> str:
    name = path.rsplit("/", 1)[-1]
    for suffix in (".step+", ".ecad+"):
        if name.endswith(suffix):
            return name[: -len(suffix)]
    return name.rsplit(".", 1)[0] if "." in name else name


def _record(consumer: dict[str, Any], via: str, count: int) -> dict[str, Any]:
    return {"item_id": consumer["item_id"], "kind": consumer["kind"],
            "path": consumer["path"], "part_number": consumer.get("part_number"),
            "via": via, "count": count}

"""Project-scoped OMP memory.

OMP chooses its own backend storage under the selected project scope. Search
results retain native IDs; local recall enforces the requested token budget.
Unsupported kind filters fail explicitly.
"""

from __future__ import annotations

import re
from pathlib import Path
from typing import Any, Mapping

_WS_RE = re.compile(r"\s+")


def estimate_tokens(text: str) -> int:
    """Cheap token estimate (~4 chars/token)."""
    if not text:
        return 0
    return max(1, (len(text) + 3) // 4)


def _normalize_content(content: str) -> str:
    return _WS_RE.sub(" ", (content or "").strip())


class ProjectMemoryUnavailable(RuntimeError):
    """The online Omp memory service could not serve the request."""


def _default_host():
    from services.agent.omp_host import get_default_omp_host  # noqa: PLC0415

    return get_default_omp_host()


def _memory_call(command: str, params: dict[str, Any]) -> dict[str, Any]:
    """Call the process-global Omp service without silently changing authority."""
    try:
        result = _default_host().memory_call(command, params)
    except Exception as exc:  # noqa: BLE001 - host/process boundary
        raise ProjectMemoryUnavailable(
            f"Agent project memory unavailable: {exc}"
        ) from exc
    if not isinstance(result, Mapping):
        raise ProjectMemoryUnavailable(
            f"Agent project memory returned a non-object for {command}"
        )
    out = dict(result)
    if out.get("ok") is False:
        reason = str(out.get("reason") or out.get("error") or "request failed")
        raise ProjectMemoryUnavailable(f"Agent project memory unavailable: {reason}")
    return out


def _project_root(project_root: str | Path) -> str:
    return str(Path(project_root).expanduser().resolve())


def _host_remember(
    project_root: str | Path,
    text: str,
    kind: str,
    source: str,
    importance: float,
) -> str | None:
    if kind != "note":
        raise ProjectMemoryUnavailable("OMP memory save does not support a kind")
    result = _memory_call(
        "memory_save",
        {
            "root": _project_root(project_root),
            "content": text,
            "source": source,
            "importance": importance,
        },
    )
    ids = result.get("ids")
    return ids[0] if isinstance(ids, list) and ids and isinstance(ids[0], str) else None


def _apply_token_budget(
    items: list[dict[str, Any]], limit: int, token_budget: int
) -> list[dict[str, Any]]:
    """Trim ranked *items* to *token_budget* / *limit*, rewriting ``tokens``.

    The first hit is truncated rather than dropped when
    it alone overruns, so recall is never empty while the store has data.
    ``tokens`` is always this module's own estimate of the returned text: a
    backend-supplied count may describe untruncated text or a different
    tokenizer, and the cap must reflect what the caller actually gets.
    """
    out: list[dict[str, Any]] = []
    used = 0
    for item in items:
        content = str(item.get("content") or "")
        tok = estimate_tokens(content)
        if out and used + tok > token_budget:
            continue
        if not out and tok > token_budget:
            content = content[: max(32, token_budget * 4 - 1)].rstrip() + "…"
            tok = estimate_tokens(content)
            item = dict(item)
            item["content"] = content
        item["tokens"] = tok
        out.append(item)
        used += tok
        if len(out) >= limit or used >= token_budget:
            break
    return out


def _host_recall(
    project_root: str | Path,
    query: str,
    limit: int,
    token_budget: int,
    kind: str | None,
) -> list[dict[str, Any]]:
    """Recall ranked Omp memories and enforce Chudware's context budget."""
    if kind:
        raise ProjectMemoryUnavailable("OMP memory search does not support a kind filter")
    params: dict[str, Any] = {
        "root": _project_root(project_root),
        "query": query,
        "limit": limit,
    }
    result = _memory_call("memory_search", params)
    hits = result.get("items")
    if not isinstance(hits, list):
        raise ProjectMemoryUnavailable("OMP memory search returned no items list")
    out: list[dict[str, Any]] = []
    for hit in hits[:limit]:
        if not isinstance(hit, Mapping):
            continue
        content = str(hit.get("content") or "")
        item = {key: hit[key] for key in ("id", "content", "source", "timestamp", "score")
                if key in hit}
        item["content"] = content
        item["tokens"] = estimate_tokens(content)
        out.append(item)
    return _apply_token_budget(out, limit, token_budget)


def remember(
    project_root: str | Path,
    content: str,
    *,
    kind: str = "note",
    source: str = "",
    importance: float = 0.5,
) -> str | None:
    """Insert a project memory, returning its backend ID (or None if empty).

    The one authority is the process-global Omp service.
    """
    text = _normalize_content(content)
    if not text:
        return None
    if len(text) > 4000:
        text = text[:3999].rstrip() + "…"
    kind = (kind or "note").strip()[:64] or "note"
    source = (source or "").strip()[:256]
    try:
        imp = float(importance)
    except (TypeError, ValueError):
        imp = 0.5
    imp = max(0.0, min(1.0, imp))

    return _host_remember(project_root, text, kind, source, imp)


def recall(
    project_root: str | Path,
    query: str,
    *,
    limit: int = 5,
    token_budget: int = 400,
    kind: str | None = None,
) -> list[dict[str, Any]]:
    """Return top memories matching *query* within *token_budget*.

    Each item: ``{id, content, kind, source, importance, score, tokens}``.
    """
    q = (query or "").strip()
    if not q:
        return []
    try:
        limit = max(1, min(20, int(limit)))
    except (TypeError, ValueError):
        limit = 5
    try:
        token_budget = max(50, min(4000, int(token_budget)))
    except (TypeError, ValueError):
        token_budget = 400

    return _host_recall(project_root, q, limit, token_budget, kind)


def format_for_context(
    hits: list[dict[str, Any]], *, header: str = "Project memory"
) -> str:
    """Render recall hits as a compact context block (empty string if none)."""
    if not hits:
        return ""
    lines = [f"[{header} — use when relevant; do not repeat verbatim unless needed]"]
    for i, h in enumerate(hits, 1):
        kind = h.get("kind") or "note"
        body = (h.get("content") or "").replace("\n", " ").strip()
        lines.append(f"{i}. ({kind}) {body}")
    return "\n".join(lines)


def stats(project_root: str | Path) -> dict[str, Any]:
    """Return project-scoped counts from Omp."""
    return _memory_call("memory_status", {"root": _project_root(project_root)})


def resolve_project_root(
    explicit: str | Path | None = None,
    *,
    cfg: dict | None = None,
) -> Path | None:
    """Best-effort project root: explicit → config workspace_dir → None."""
    if explicit:
        p = Path(explicit).expanduser()
        try:
            p = p.resolve()
        except OSError:
            pass
        if p.is_dir():
            return p
    try:
        from services.agent.config import workspace_dir  # noqa: PLC0415

        d = workspace_dir(cfg)
        if d is not None and Path(d).is_dir():
            return Path(d)
    except Exception:  # noqa: BLE001
        pass
    return None

"""Project-scoped OMP memory.

OMP chooses its own backend storage under the selected project scope. Search
results retain native IDs; local recall enforces the requested token budget.
Unsupported kind filters fail explicitly. OMP stores no kind, so ``remember`` writes it
into the text. Only the Local and Full recall backends take notes from Chudware.
"""

from __future__ import annotations

import json
import logging
import os
import re
import threading
import uuid
from contextvars import Context, copy_context
from pathlib import Path
from typing import Any, Mapping

log = logging.getLogger("chudware.project_memory")

_WS_RE = re.compile(r"\s+")

#: Backend -> its name in Settings. These choose for themselves what to remember.
_OWN_CHOICE_BACKENDS = {"sharpshooter": "Decisions", "hindsight": "Hindsight"}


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
    return _checked(command, result)


def _checked(command: str, result: Any) -> dict[str, Any]:
    if not isinstance(result, Mapping):
        raise ProjectMemoryUnavailable(
            f"Agent project memory returned a non-object for {command}"
        )
    out = dict(result)
    if out.get("ok") is False:
        reason = str(out.get("reason") or out.get("error") or "request failed")
        raise ProjectMemoryUnavailable(f"Agent project memory unavailable: {reason}")
    if command == "memory_save" and out.get("stored") == 0:
        raise ProjectMemoryUnavailable(str(out.get("message") or "the note was not stored"))
    return out


def _project_root(project_root: str | Path) -> str:
    return str(Path(project_root).expanduser().resolve())


def _note(project_root: str | Path, content: str, kind: str, source: str,
          importance: float) -> dict[str, Any] | None:
    """The ``memory_save`` parameters for one note, or None when it is empty."""
    text = _normalize_content(content)
    if not text:
        return None
    kind = (kind or "note").strip()[:64] or "note"
    if kind != "note":
        text = f"[{kind}] {text}"
    if len(text) > 4000:
        text = text[:3999].rstrip() + "…"
    try:
        imp = float(importance)
    except (TypeError, ValueError):
        imp = 0.5
    return {
        "root": _project_root(project_root),
        "content": text,
        "source": (source or "").strip()[:256],
        "importance": max(0.0, min(1.0, imp)),
    }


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


#: Who asked, the request's context, the note and its copy on disk. Notes of different askers
#: never mix.
_queue: list[tuple[Any, Context, dict[str, Any], Path | None]] = []
_queue_lock = threading.Lock()
_saver: threading.Thread | None = None
_failures: dict[Any, str] = {}


#: How many later workers try to save a note before it is given up.
_UNSAVED_TRIES = 3


def _unsaved_dir() -> Path:
    from services import paths  # noqa: PLC0415

    return paths.RUNTIME / "unsaved_notes"


def _keep(note: dict[str, Any], transcript: str) -> Path | None:
    """Write *note* to disk until Omp has it: a save takes many seconds, and closing the app
    ends the worker within two. *transcript* is the file of the chat it comes from."""
    path = _unsaved_dir() / f"{os.getpid()}-{uuid.uuid4().hex}-0.json"
    temporary = path.with_suffix(".tmp")
    try:
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        temporary.write_text(json.dumps(
            {"note": note, "transcript": transcript if transcript and Path(transcript).is_file() else ""},
        ), encoding="utf-8")
        temporary.replace(path)
    except OSError as exc:
        log.warning("Could not keep a copy of a note until it is saved: %s", exc)
        return None
    return path


def save_unsaved() -> None:
    """Save the notes an earlier worker was ended too soon to save. Call once, at worker start.

    One that Omp had stored after all is not doubled: Omp keeps one entry for the same text.
    Notes of a chat deleted since are dropped, and so are all of them when Project memory now
    takes no notes.
    """
    from services.agent.config import memory_backend  # noqa: PLC0415
    from services.agent.ledger import chat_deleted  # noqa: PLC0415
    from services.sim.jobs import pid_alive  # noqa: PLC0415

    left = sorted(_unsaved_dir().glob("*.*"))
    if not left:
        return
    unwanted = memory_backend() in ("off", *_OWN_CHOICE_BACKENDS)
    for path in left:
        pid, name, tries = path.stem.split("-")
        if int(pid) != os.getpid() and pid_alive(int(pid)):
            continue  # that worker is saving it
        if path.suffix == ".tmp":
            path.unlink(missing_ok=True)  # it ended while writing the note
            continue
        try:
            # Of several workers that start together, the one that renames it saves it.
            mine = path.rename(path.with_name(f"{os.getpid()}-{name}-{int(tries) + 1}.json"))
        except OSError:
            continue
        kept = json.loads(mine.read_text(encoding="utf-8"))
        note = kept["note"]
        if unwanted or kept["transcript"] and chat_deleted(mine, Path(kept["transcript"])):
            mine.unlink()
            continue
        if int(tries) >= _UNSAVED_TRIES:
            log.warning("Gave up saving a note to project memory after %d tries", _UNSAVED_TRIES)
            mine.unlink()
            continue
        _enqueue((None, False), note, mine)


def _enqueue(asker: Any, note: dict[str, Any], copy: Path | None) -> str:
    """Queue *note* for the background thread; return an earlier failure not yet reported."""
    global _saver
    with _queue_lock:
        _queue.append((asker, copy_context(), note, copy))
        failure = _failures.pop(asker, "")
        if _saver is None:
            _saver = threading.Thread(target=_save_queued, name="project-memory", daemon=True)
            _saver.start()
    return failure


def remember(
    project_root: str | Path,
    content: str,
    *,
    kind: str = "note",
    source: str = "",
    importance: float = 0.5,
    transcript: str = "",
) -> str:
    """Save a note in the background; return where it stands, for the caller to report:
    "saving" with any earlier failure, or "not copied" with the reason.

    A save starts an Omp process, so notes that arrive while one is being saved share the
    next process. A failed save is logged and reported by the next call. When the worker ends
    before the save does, the next worker saves the note (``save_unsaved``), unless the chat
    whose file is *transcript* was deleted.
    """
    from services.agent import request_context  # noqa: PLC0415
    from services.agent.config import memory_backend  # noqa: PLC0415

    backend = memory_backend()
    if backend in _OWN_CHOICE_BACKENDS:
        return (f"not copied: with Project memory set to {_OWN_CHOICE_BACKENDS[backend]}, "
                "the Copilot chooses what to remember")
    note = _note(project_root, content, kind, source, importance)
    if note is None:
        return "not copied: no text"
    delegate = "control_delegate" in request_context.current_context()
    # The next worker saves a kept note as the desktop user, so never keep one of a cell or of a
    # delegate, whose notes are refused.
    copy = None if delegate or request_context.in_cell() else _keep(note, transcript)
    failure = _enqueue((request_context.owner_key(), delegate), note, copy)
    return f"saving; an earlier note was not saved: {failure}" if failure else "saving"


def _save_queued() -> None:
    global _saver
    while True:
        with _queue_lock:
            if not _queue:
                _saver = None
                return
            asker, context, first, _ = _queue[0]
            batch = [(note, copy) for who, _, note, copy in _queue
                     if (who, note["root"]) == (asker, first["root"])]
            _queue[:] = [entry for entry in _queue
                         if (entry[0], entry[2]["root"]) != (asker, first["root"])]
        reason = ""
        try:
            results = context.run(_default_host().memory_calls, "memory_save", [note for note, _ in batch])
            for result, (_, copy) in zip(results, batch):
                if copy is not None:  # an answer, saved or refused; without one the copy stays
                    copy.unlink(missing_ok=True)
                try:
                    _checked("memory_save", result)
                except ProjectMemoryUnavailable as exc:
                    reason = str(exc)
        except Exception as exc:  # noqa: BLE001 - host/process boundary
            reason = str(exc) or type(exc).__name__
        if reason:
            log.warning("Notes were not saved to project memory: %s", reason)
            with _queue_lock:
                _failures[asker] = reason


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

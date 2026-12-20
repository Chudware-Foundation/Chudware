"""workspace_tools.py — MCP tools for the multi-doc workspace.

Family: ``workspace``.
Risk: ``workspace_status`` → read (added to _READ_EXACT in tool_registry);
      all other workspace tools → write (default, lease-gated upstream).

Contract: contracts/advisor.md §12 (leases), §13 (buildgraph), §2.14.
"""
from __future__ import annotations

import difflib
import json
import os
import sys
from typing import Any

from services.mcp import core_bridge as cb
from services.mcp.tool_registry import model_selectors
from services.agent import request_context


def _current_doc_id() -> str:
    """The document this process is pointed at, or "" — never raises.

    Read out of the ALREADY-LOADED cad_tools module (whichever identity this
    package was imported under). Importing it fresh here would mint a SECOND
    cad_tools object with its own _CUR — the 12x-autosave bug class — and a
    cad_tools that was never loaded has no current document anyway.
    """
    for name in (f"{__package__}.cad_tools", "services.mcp.cad_tools",
                 "services.mcp.cad_tools"):
        mod = sys.modules.get(name)
        if mod is None:
            continue
        try:
            return str(getattr(mod, "_CUR", {}).get("doc_id") or "")
        except Exception:  # noqa: BLE001
            return ""
    return ""


def _turn_project_dir() -> str:
    """The project directory of the current turn, or "" when none is set.

    The online turn binds request-local roots (services/agent/online_turn.py).
    The project dir has priority over the filesystem root.
    """
    for key in ("CHUDWARE_PROJECT_DIR", "CHUDWARE_FS_ROOT"):
        raw = request_context.root_value(key).strip()
        if raw:
            return os.path.normpath(os.path.abspath(os.path.expanduser(raw)))
    return ""


def _doc_location(path: Any, project: str) -> str:
    """Classify an open document: "project", "outside_project" or "unsaved"."""
    if not path:
        return "unsaved"
    if not project:
        return "outside_project"
    p = os.path.normpath(os.path.abspath(str(path)))
    try:
        inside = os.path.commonpath([p, project]) == project
    except ValueError:  # different drives on Windows
        inside = False
    return "project" if inside else "outside_project"


#: Document-row fields every compact listing keeps.
_ROW_KEEP = ("doc_id", "name", "kind", "feature_count", "dirty", "path", "location", "revision")
#: Kept only when they say something (true or nonzero).
_ROW_FLAGS = ("empty", "component_count", "human_dirty", "other_writer", "presented",
              "native_source_edited", "mesh_reference_count", "held_by")


def compact_doc_row(row: Any) -> Any:
    """One open document as an agent needs it to choose a doc_id.

    The engine's row also carries save/metadata revisions, file stamps, writer
    bookkeeping and presentation order, about 70% of a listing the agent re-reads
    many times per chat. ``detail=True`` on the listing tools returns full rows.
    """
    if not isinstance(row, dict):
        return row
    out = {k: row[k] for k in _ROW_KEEP if k in row}
    out.update({k: row[k] for k in _ROW_FLAGS if row.get(k)})
    if not row.get("path") and row.get("native_source_path"):
        out["native_source_path"] = row["native_source_path"]
    return out


def _turn_snapshot(ts: str, detail: bool = True) -> dict:
    """The real workspace of a turn that has no multi-doc session.

    GUI chat turns and plain MCP clients never register a WorkspaceSession: only
    a multi-doc orchestration does. Their workspace is the project directory of
    the turn plus the documents open in the engine. Report that state, or say
    exactly which part is unavailable. Never report an empty list as success.
    """
    project = _turn_project_dir()
    out: dict[str, Any] = {
        "schema": "aicad.workspace/1",
        "scope": "turn",
        "run_id": "",
        "ts": ts,
        "project_dir": project,
        "current_doc_id": _current_doc_id(),
    }
    try:
        listed = cb.call("doc_list", {}) or {}
    except Exception as exc:  # noqa: BLE001 - reported to the caller, not hidden
        out.update(
            ok=False,
            reason="engine_unavailable",
            error=f"The engine did not return the open documents: {exc}",
            hint=("Use fs_list() to see the project files. Call workspace_status() "
                  "again when the engine is available."),
        )
        return out
    try:
        cb.lease_documents(listed.get("docs") or [])
    except Exception as exc:  # noqa: BLE001 — do not advertise unleased handles
        out.update(ok=False, reason="document_lease_failed",
                   error=f"Could not retain a listed document: {exc}",
                   hint="Call workspace_status() again to obtain current document IDs.")
        return out
    docs = []
    for row in listed.get("docs") or []:
        if isinstance(row, dict) and row.get("doc_id"):
            full = {**row, "location": _doc_location(row.get("path"), project)}
            docs.append(full if detail else compact_doc_row(full))
    out.update(ok=True, docs=docs)
    out["note"] = (
        "No multi-doc workspace session is registered. docs lists every document "
        "that is open in the engine."
    )
    if not project:
        out["note"] += " This turn has no project directory."
    return out


def _set_project_state_file() -> str | None:
    """Where a supervised worker keeps its set_project choice for the next worker.

    reload_server starts a new worker under the same supervisor (services/mcp/supervisor.py),
    and a worker crash does too; the choice lived in the old worker's environment only, so
    every reload sent saves back to the client's root until set_project was called again.
    Keyed by the supervisor's pid, so another connection's choice is never picked up."""
    if not os.environ.get("CHUDWARE_MCP_WORKER"):
        return None
    if sys.platform == "win32":
        import tempfile  # noqa: PLC0415

        folder = os.path.join(tempfile.gettempdir(), "chudware")
    else:
        xdg = os.environ.get("XDG_RUNTIME_DIR")
        if xdg and os.path.isdir(xdg):
            folder = os.path.join(xdg, "chudware")
        else:
            from services.paths import owned_tmp_dir  # noqa: PLC0415

            folder = owned_tmp_dir()
            if not folder:
                return None
    return os.path.join(folder, f"mcp-project-{os.getppid()}.json")


def restore_set_project() -> bool:
    """Re-adopt the folder an earlier worker of this connection chose with set_project."""
    path = _set_project_state_file()
    if not path:
        return False
    try:
        with open(path, encoding="utf-8") as f:
            state = json.load(f)
    except (OSError, ValueError):
        return False
    folder = state.get("project_dir") if isinstance(state, dict) else None
    if state.get("supervisor_pid") != os.getppid() or not isinstance(folder, str):
        return False
    from services.mcp import server as srv  # noqa: PLC0415 — the server imports this module

    if not srv._project_candidate(folder):
        return False
    srv._adopt_project_dir(folder)
    return True


def _set_project_dir(path: str) -> dict:
    """Adopt `path` as this server process's project folder (see set_project)."""
    if request_context.in_cell():
        return {"ok": False, "code": "managed_by_app",
                "error": "This turn's project folder comes from the app; it is not changed here."}
    raw = os.path.expanduser(str(path or "").strip())
    if not raw or not os.path.isabs(raw):
        return {"ok": False, "code": "absolute_path_required",
                "error": f"set_project needs an absolute folder path (got {path!r})."}
    folder = os.path.normpath(os.path.realpath(raw))
    from services.mcp import server as srv  # noqa: PLC0415 — the server imports this module

    if not srv._project_candidate(folder):
        return {"ok": False, "code": "not_a_project_folder", "path": folder,
                "error": ("Not usable as a project folder: it must be an existing, writable "
                          "folder that is not the home folder, a drive root or a Chudware "
                          "source checkout.")}
    previous = _turn_project_dir()
    srv._adopt_project_dir(folder)
    srv._roots_checked = True  # never re-adopt a client root over an explicit choice
    out = {"ok": True, "project_dir": folder, "previous": previous or None}
    state = _set_project_state_file()
    if state:
        try:
            os.makedirs(os.path.dirname(state), mode=0o700, exist_ok=True)
            tmp = f"{state}.{os.getpid()}.tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump({"supervisor_pid": os.getppid(), "project_dir": folder}, f)
            os.replace(tmp, state)
        except OSError:
            out["warning_reload"] = "could not record the choice; call set_project again after reload_server."
    fs_root = (os.environ.get("CHUDWARE_FS_ROOT") or "").strip()
    if fs_root and os.path.normpath(os.path.realpath(fs_root)) != folder:
        out["warning"] = (f"CHUDWARE_FS_ROOT={fs_root} is set by the server's configuration "
                          "and still jails fs_read/fs_write and ops_file there.")
    return out


def register_workspace_tools(mcp) -> None:
    """Register workspace tools under the ``workspace`` family."""

    @mcp.tool()
    def set_project(path: str) -> dict:
        """Set this session's project folder when workspace_status shows the wrong one.

        path: an absolute, existing, writable folder (not the home folder, a drive root or a
        Chudware source checkout). New parts save there, relative paths and
        add_features(ops_file=...) resolve under it, and project_dir in workspace_status
        follows. It applies to this connection only, so it does not move another session's
        project, and it survives reload_server; an in-app turn's folder comes from the app and is refused
        (managed_by_app). Returns project_dir and the previous one.
        """
        return _set_project_dir(path)

    @mcp.tool()
    @model_selectors("run_id")
    def workspace_status(run_id: str = "", detail: bool = False) -> dict:
        """Return the project directory, open documents and workspace status.

        Turn documents list doc_id, name, kind, feature_count, dirty, path,
        location and revision (plus flags that are set); detail=True returns
        the engine's full rows (save revisions, file stamps, writers).

        Omit run_id for the turn snapshot, or the session snapshot when exactly
        one multi-doc session is registered. Select a registered session by
        run_id; a chat turn ID is not a session ID. Unknown or ambiguous sessions
        return available IDs. Turn documents are marked project, outside_project
        or unsaved; sessions include owners, status and latest render.
        """
        from services.agent import workspace as ws

        reg = ws._session_registry
        rid = (run_id or "").strip()
        if not rid:
            if not reg:
                return _turn_snapshot(ws._now(), detail=bool(detail))
            if len(reg) > 1:
                known = sorted(reg.keys())
                return {
                    "ok": False,
                    "schema": "aicad.workspace/1",
                    "reason": "run_id_required",
                    "run_id": "",
                    "error": f"{len(reg)} multi-doc workspace sessions are registered.",
                    "known_run_ids": known,
                    "hint": "Give run_id to select one session.",
                    "do_instead": [f"workspace_status(run_id='{k}')" for k in known],
                }
            session = next(iter(reg.values()))
        else:
            session = reg.get(rid)
            if session is None:
                if request_context.in_cell():
                    return {"ok": False, "error": "not_found", "reason": "not_found"}
                # Production code registers a WorkspaceSession only for a multi-doc
                # orchestration. A GUI chat turn ("gui-...") or a mission run id
                # never resolves here, so the error must teach the call that works.
                known = sorted(reg.keys())
                close = difflib.get_close_matches(rid, known, n=1, cutoff=0.5)
                out: dict[str, Any] = {
                    "ok": False,
                    "schema": "aicad.workspace/1",
                    "reason": "unknown_run_id",
                    "run_id": rid,
                    "error": f"no multi-doc workspace session has run_id={rid!r}",
                    "known_run_ids": known,
                    "did_you_mean": (close[0] if close else ""),
                    "docs": [],
                }
                if known:
                    out["hint"] = (
                        "Registered workspace sessions: "
                        + ", ".join(repr(k) for k in known)
                        + (f". Closest to {rid!r} is {close[0]!r} — call "
                           f"workspace_status(run_id='{close[0]}') if that is the one "
                           "you meant (not resolved for you)." if close else "")
                        + " workspace_status() with no run_id picks the ambient session."
                    )
                    out["do_instead"] = [
                        f"workspace_status(run_id='{known[0]}')",
                        "workspace_status()  # ambient session",
                    ]
                else:
                    out["hint"] = (
                        "No multi-doc workspace session is registered. A chat turn run "
                        "id does not name a session. Call workspace_status() with no "
                        "run_id to get the project directory and the open documents."
                    )
                    out["do_instead"] = ["workspace_status()", "list_parts()"]
                    cur = _current_doc_id()
                    if cur:
                        out["current_doc_id"] = cur
                return out
        snapshot = session.workspace_status()
        cb.lease_documents(snapshot.get("docs") or [])
        return {"ok": True, "scope": "session", **snapshot}

    @mcp.tool()
    @model_selectors("run_id")
    def workspace_doc_events(
        run_id: str,
        doc_id: str,
        since_seq: int = 0,
    ) -> dict:
        """Return per-doc event stream entries starting at *since_seq*.

        Events are 0-indexed lines in the JSONL stream.  Pass the count of
        previously-received events as *since_seq* to get only new events.
        Suitable for incremental polling by the GUI.

        Risk: read.
        """
        from services.agent.workspace import read_doc_events

        try:
            events = read_doc_events(run_id, doc_id, since_seq=since_seq)
        except KeyError:
            if request_context.in_cell():
                return {"ok": False, "error": "not_found", "reason": "not_found"}
            raise
        return {
            "ok": True,
            "run_id": run_id,
            "doc_id": doc_id,
            "since_seq": since_seq,
            "events": events,
            "count": len(events),
        }

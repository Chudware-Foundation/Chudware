"""Workspace storage accounting and internal-state pruning for the demo front door.

A workspace is ``<root>/<sid>/{work,data,actors}``. The visitor's 1 GiB cap is for *their*
files; the agent's per-actor state under ``actors/<actor>/`` also holds Chudware's own
regenerable state, which is accounted separately and kept bounded here:

* ``tmp`` and ``run`` -- per-container scratch (TMPDIR, solver caches such as
  ``chudware-sim-cache-<pid>``, sockets). Wiped before every container start, so they
  never outlive a session.
* ``cache``, ``home/.omp`` -- XDG cache and the agent runtime's own state. LRU-pruned.
* ``data/<owner>/sim_jobs`` -- the simulation job spool, which ``services/sim/jobs.py``
  compacts itself (newest jobs kept whole, older ones reduced to their summary).
* ``data/<owner>/chudware-demo-*`` -- per-turn agent scratch left behind by a crash.

Everything else under ``actors`` (conversation transcripts, bug reports) is the visitor's
and is charged to them. Internal state beyond ``internal_budget`` that pruning could not
remove is charged too, so nothing written into a workspace is unbounded.

Stdlib only: on the real host the files belong to the container's mapped subuid, so the
front door runs this file as a script under ``podman unshare``; tests call it in-process.
"""

from __future__ import annotations

import json
import os
import shutil
import stat
import sys
import time

USER_MOUNTS = ("work", "data", "actors")
# Live pruning never touches scratch younger than this: a running solve may be using it.
TMP_MIN_AGE = 3600.0
# Agent-runtime files the live pruner may remove (logs and download caches); databases and
# configuration under ~/.omp are only ever charged, never deleted under a running agent.
OMP_PRUNABLE = ("cache", "logs", "debug")
SCRATCH = ("tmp", "run")


def _size(path: str) -> int:
    try:
        info = os.lstat(path)
    except OSError:
        return 0
    return info.st_size if stat.S_ISREG(info.st_mode) else 0


def _tree(path: str) -> int:
    total = 0
    for dirpath, _dirs, files in os.walk(path):
        for name in files:
            total += _size(os.path.join(dirpath, name))
    return total


def _children(path: str) -> list[str]:
    try:
        return sorted(e.name for e in os.scandir(path) if e.is_dir(follow_symlinks=False))
    except OSError:
        return []


def internal_roots(workspace: str) -> dict[str, list[str]]:
    """Internal directories of a workspace, by category (paths need not exist)."""
    roots: dict[str, list[str]] = {"scratch": [], "cache": [], "agent": [], "spool": [], "turn": []}
    actors = os.path.join(workspace, "actors")
    for actor in _children(actors):
        base = os.path.join(actors, actor)
        roots["scratch"] += [os.path.join(base, name) for name in SCRATCH]
        roots["cache"].append(os.path.join(base, "cache"))
        roots["agent"].append(os.path.join(base, "home", ".omp"))
        data = os.path.join(base, "data")
        for owner in _children(data):
            roots["spool"].append(os.path.join(data, owner, "sim_jobs"))
            roots["turn"] += [os.path.join(data, owner, name)
                              for name in _children(os.path.join(data, owner))
                              if name.startswith("chudware-demo-")]
    return roots


def measure(workspace: str) -> dict[str, object]:
    """``{"total": bytes, "user": bytes, "internal": bytes, "by_kind": {...}}``."""
    total = sum(_tree(os.path.join(workspace, sub)) for sub in USER_MOUNTS)
    by_kind = {kind: sum(_tree(p) for p in paths)
               for kind, paths in internal_roots(workspace).items()}
    internal = sum(by_kind.values())
    return {"total": total, "user": max(0, total - internal), "internal": internal,
            "by_kind": by_kind}


def _clear(path: str) -> None:
    """Remove everything beneath ``path`` (kept itself); symlinks are never followed."""
    for entry in _entries(path):
        full = os.path.join(path, entry.name)
        if entry.is_dir(follow_symlinks=False):
            shutil.rmtree(full, ignore_errors=True)
        else:
            try:
                os.unlink(full)
            except OSError:
                pass


def _entries(path: str) -> list[os.DirEntry]:
    try:
        return list(os.scandir(path))
    except OSError:
        return []


def _files(path: str) -> list[tuple[float, int, str]]:
    """(last use, size, path) of the regular files below ``path``."""
    out = []
    for dirpath, _dirs, files in os.walk(path):
        for name in files:
            full = os.path.join(dirpath, name)
            try:
                info = os.lstat(full)
            except OSError:
                continue
            if stat.S_ISREG(info.st_mode):
                out.append((max(info.st_atime, info.st_mtime), info.st_size, full))
    return out


def prune(workspace: str, budget: int, *, fresh: bool, now: float | None = None) -> dict[str, object]:
    """Bound the internal state, then return :func:`measure` of what is left.

    ``fresh`` (no container is running): scratch and stale per-turn agent directories
    are wiped outright. Live: only scratch files untouched for :data:`TMP_MIN_AGE` may go.
    Then, while internal state exceeds 3/4 of ``budget``, the least recently used cache
    files go first (XDG cache, the agent runtime's caches/logs, old scratch). The job
    spool is left to its owner, which keeps result summaries.
    """
    now = time.time() if now is None else now
    roots = internal_roots(workspace)
    if fresh:
        for path in roots["scratch"]:
            _clear(path)
        for path in roots["turn"]:
            shutil.rmtree(path, ignore_errors=True)
    usage = measure(workspace)
    excess = int(usage["internal"]) - budget * 3 // 4
    if excess > 0:
        candidates = []
        for path in roots["cache"]:
            candidates += _files(path)
        for path in roots["agent"]:
            for name in OMP_PRUNABLE:
                candidates += _files(os.path.join(path, name))
        for path in roots["scratch"]:
            candidates += [c for c in _files(path) if now - c[0] >= TMP_MIN_AGE]
        for _used, size, path in sorted(candidates):
            if excess <= 0:
                break
            try:
                os.unlink(path)
            except OSError:
                continue
            excess -= size
        usage = measure(workspace)
    return usage


def main(argv: list[str]) -> int:
    if len(argv) == 2 and argv[0] == "measure":
        result = measure(argv[1])
    elif len(argv) == 3 and argv[0] in ("prune", "fresh") and argv[2].isdigit():
        result = prune(argv[1], int(argv[2]), fresh=argv[0] == "fresh")
    else:
        print("usage: storage.py measure <workspace> | prune|fresh <workspace> <budget>",
              file=sys.stderr)
        return 2
    print(json.dumps(result))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

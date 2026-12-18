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


_DIR = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC

# Every path below a workspace is reached one component at a time through directory
# descriptors opened with O_NOFOLLOW. The visitor's container can write most of the tree,
# and this runs with the host's authority over all workspaces: a symlink planted at or
# above an internal directory must never redirect a size or, worse, a delete.
Parts = tuple[str, ...]


def _open(workspace: str, parts: Parts = ()) -> int | None:
    """A descriptor for ``workspace/parts``, or None if any component is not a real directory."""
    try:
        fd = os.open(workspace, _DIR)
    except OSError:
        return None
    for part in parts:
        try:
            child = os.open(part, _DIR, dir_fd=fd)
        except OSError:
            child = None
        os.close(fd)
        if child is None:
            return None
        fd = child
    return fd


def _walk(workspace: str, parts: Parts):
    """(directory parts, file name, lstat) of every regular file below ``workspace/parts``."""
    fd = _open(workspace, parts)
    if fd is None:
        return
    try:
        for dirpath, _dirs, files, dirfd in os.fwalk(".", dir_fd=fd):
            sub = tuple(p for p in dirpath.split(os.sep) if p not in ("", "."))
            for name in files:
                try:
                    info = os.stat(name, dir_fd=dirfd, follow_symlinks=False)
                except OSError:
                    continue
                if stat.S_ISREG(info.st_mode):
                    yield parts + sub, name, info
    finally:
        os.close(fd)


def _tree(workspace: str, parts: Parts) -> int:
    return sum(info.st_size for _dir, _name, info in _walk(workspace, parts))


def _children(workspace: str, parts: Parts) -> list[str]:
    fd = _open(workspace, parts)
    if fd is None:
        return []
    try:
        with os.scandir(fd) as entries:
            return sorted(e.name for e in entries if e.is_dir(follow_symlinks=False))
    except OSError:
        return []
    finally:
        os.close(fd)


def internal_roots(workspace: str) -> dict[str, list[Parts]]:
    """Internal directories of a workspace, by category, as path parts below it.

    They need not exist.
    """
    roots: dict[str, list[Parts]] = {"scratch": [], "cache": [], "agent": [], "spool": [],
                                     "turn": []}
    for actor in _children(workspace, ("actors",)):
        base = ("actors", actor)
        roots["scratch"] += [base + (name,) for name in SCRATCH]
        roots["cache"].append(base + ("cache",))
        roots["agent"].append(base + ("home", ".omp"))
        data = base + ("data",)
        for owner in _children(workspace, data):
            roots["spool"].append(data + (owner, "sim_jobs"))
            roots["turn"] += [data + (owner, name)
                              for name in _children(workspace, data + (owner,))
                              if name.startswith("chudware-demo-")]
    return roots


def measure(workspace: str) -> dict[str, object]:
    """``{"total": bytes, "user": bytes, "internal": bytes, "by_kind": {...}}``."""
    total = sum(_tree(workspace, (sub,)) for sub in USER_MOUNTS)
    by_kind = {kind: sum(_tree(workspace, p) for p in paths)
               for kind, paths in internal_roots(workspace).items()}
    internal = sum(by_kind.values())
    return {"total": total, "user": max(0, total - internal), "internal": internal,
            "by_kind": by_kind}


def _remove(workspace: str, parts: Parts, name: str, *, tree: bool = False) -> bool:
    """Delete ``name`` inside ``workspace/parts``; a symlink is unlinked, never entered."""
    fd = _open(workspace, parts)
    if fd is None:
        return False
    try:
        if tree:
            shutil.rmtree(name, dir_fd=fd)
        else:
            os.unlink(name, dir_fd=fd)
        return True
    except OSError:
        return False
    finally:
        os.close(fd)


def _clear(workspace: str, parts: Parts) -> None:
    """Remove everything beneath ``workspace/parts`` (kept itself)."""
    fd = _open(workspace, parts)
    if fd is None:
        return
    try:
        with os.scandir(fd) as entries:
            found = [(e.name, e.is_dir(follow_symlinks=False)) for e in entries]
    except OSError:
        found = []
    finally:
        os.close(fd)
    for name, is_dir in found:
        _remove(workspace, parts, name, tree=is_dir)


def _files(workspace: str, parts: Parts) -> list[tuple[float, int, Parts, str]]:
    """(last use, size, directory parts, name) of the regular files below ``workspace/parts``."""
    return [(max(info.st_atime, info.st_mtime), info.st_size, where, name)
            for where, name, info in _walk(workspace, parts)]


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
        for parts in roots["scratch"]:
            _clear(workspace, parts)
        for parts in roots["turn"]:
            _remove(workspace, parts[:-1], parts[-1], tree=True)
    usage = measure(workspace)
    excess = int(usage["internal"]) - budget * 3 // 4
    if excess > 0:
        candidates = []
        for parts in roots["cache"]:
            candidates += _files(workspace, parts)
        for parts in roots["agent"]:
            for name in OMP_PRUNABLE:
                candidates += _files(workspace, parts + (name,))
        for parts in roots["scratch"]:
            candidates += [c for c in _files(workspace, parts) if now - c[0] >= TMP_MIN_AGE]
        for _used, size, where, name in sorted(candidates):
            if excess <= 0:
                break
            if _remove(workspace, where, name):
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

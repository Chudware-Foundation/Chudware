"""services.plm.branches — lightweight branching over the content-addressed vault.

Branches are named refs into the existing dulwich object store (cheap: a branch is
a single pointer; blobs/trees are shared). No git vocabulary is surfaced to users
— the public names are create / list / switch / merge.

Merge strategy is format-aware:

* ``.step+`` (text superset): feature-list 3-way merge. Features are ordered ops
  with stable ids — merge = id-based union; conflict when the same id was
  modified on both sides relative to the common base. Conflicts are returned as
  a structured list (never silent).
* ECAD boards: net / component (footprint) id-based merge, same rule.
* Binary / unknown paths: whole-file; conflict when both sides modified.
* A file only one side changed is taken whole, with its picture. A file both sides
  changed in the same place needs an answer: ``choices`` maps its item id to ``src``
  or ``dst`` and that side's version of the file wins.

Nothing unsaved is lost: switching away from a branch, and merging into the branch
being worked on, first save the working files as an automatic version there.

AI-VC checkpoints stay per-branch: the store root is
``.aicadvault/ai_vc/<branch>/``.

RPC surface (worker)::

    plm_branch_create  {path, name, from?, switch?}
    plm_branch_list    {path}
    plm_branch_switch  {path, name}
    plm_branch_merge   {path, src, dst?, preview?, choices?}
                       → {ok, conflicts:[…], changes:[…], conflict_items:[…], commit?}
    plm_branch_delete  {path, name}
"""
from __future__ import annotations

import copy
import json
import re
import time
from pathlib import Path
from typing import Any

from services.plm import (
    doctypes, generic_snapshot, gitbind, history as hist, manifest as manifest_mod, snapshot,
)
from services.plm.vault import Vault, VaultError, _now_iso, _user_author

# ---------------------------------------------------------------------------
# constants
# ---------------------------------------------------------------------------

DEFAULT_BRANCH = "main"
_BRANCH_REF_PREFIX = b"refs/aicad/branches/"
_BRANCH_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._/-]{0,63}$")

# Ordered list keys we merge id-based for CAD / ECAD documents.
_LIST_KEYS_STEP = ("features",)
_LIST_KEYS_ECAD = ("nets", "components", "footprints", "tracks", "vias", "zones", "pads")

_LIST_KEYS_ASM = ("components", "mates")
_LIST_KEYS_DRAWING = ("views", "dims", "dimensions", "annotations")


# ---------------------------------------------------------------------------
# name / ref helpers
# ---------------------------------------------------------------------------

def _normalize_name(name: str) -> str:
    n = "-".join(str(name or "").split())   # "Lighter arm" is a fine thing to type
    if not n:
        raise VaultError("invalid_mode", "give the branch a name")
    if n in (".", "..") or n.startswith("/") or n.endswith("/"):
        raise VaultError("invalid_mode", "that branch name is not allowed")
    if not _BRANCH_NAME_RE.match(n):
        raise VaultError(
            "invalid_mode",
            "branch names use letters, numbers, dots, dashes, underscores, or slashes",
        )
    return n


def _ref_key(name: str) -> bytes:
    return _BRANCH_REF_PREFIX + name.encode("utf-8")


def _iso_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


# ---------------------------------------------------------------------------
# branch meta (side table: display names + created_at; tips live in git refs)
# ---------------------------------------------------------------------------

def _meta_path(vault: Vault) -> Path:
    return vault._bind.vault_dir / "branches" / "meta.json"


def _read_meta(vault: Vault) -> dict[str, Any]:
    p = _meta_path(vault)
    if not p.is_file():
        return {"active": DEFAULT_BRANCH, "branches": {}}
    try:
        data = json.loads(p.read_text("utf-8"))
        if not isinstance(data, dict):
            return {"active": DEFAULT_BRANCH, "branches": {}}
        data.setdefault("active", DEFAULT_BRANCH)
        data.setdefault("branches", {})
        if not isinstance(data["branches"], dict):
            data["branches"] = {}
        return data
    except Exception:  # noqa: BLE001
        return {"active": DEFAULT_BRANCH, "branches": {}}


def _write_meta(vault: Vault, meta: dict[str, Any]) -> None:
    p = _meta_path(vault)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(meta, indent=2, sort_keys=True) + "\n", "utf-8", newline="\n")


# ---------------------------------------------------------------------------
# gitbind ref helpers (kept here so gitbind stays linear-history primary)
# ---------------------------------------------------------------------------

def _ensure_ref_api(bind: gitbind.GitBinding) -> None:
    """No-op marker — ref ops use the dulwich repo directly via bind._repo."""
    _ = bind


def _get_branch_tip(bind: gitbind.GitBinding, name: str) -> str | None:
    key = _ref_key(name)
    try:
        raw = bind._repo.refs[key]
    except KeyError:
        # fall back to legacy heads/master when bootstrapping main
        if name == DEFAULT_BRANCH:
            return bind.head_commit()
        return None
    if isinstance(raw, bytes):
        return raw.decode("ascii")
    return str(raw) if raw else None


def _set_branch_tip(bind: gitbind.GitBinding, name: str, commit_hex: str) -> None:
    bind._repo.refs[_ref_key(name)] = commit_hex.encode("ascii")


def _set_head_to(bind: gitbind.GitBinding, commit_hex: str) -> None:
    """Point HEAD at *commit_hex* (detached-style absolute ref)."""
    bind._repo.refs[b"HEAD"] = commit_hex.encode("ascii")


def _commit_with_parents(
    bind: gitbind.GitBinding,
    files: dict[str, bytes],
    meta: gitbind.EntryMeta,
    parents: list[str],
) -> str:
    """Commit *files* with an explicit parent list (1 = linear, 2 = merge)."""
    from dulwich.objects import Commit

    obj_store = bind._repo.object_store
    root = bind._build_tree(files)
    commit = Commit()
    commit.tree = root.id
    commit.parents = [p.encode("ascii") for p in parents if p]
    who = f"{meta.author_name} <{meta.author_email}>".encode("utf-8")
    commit.author = commit.committer = who
    when = meta.authored_at if meta.authored_at is not None else int(time.time())
    commit.author_time = commit.commit_time = when
    commit.author_timezone = commit.commit_timezone = 0
    body = meta.message or ""
    trailer = f"chudware-plm-kind: {meta.kind}\n"
    if meta.scope and meta.scope != "design":
        trailer += f"chudware-plm-scope: {meta.scope}\n"
    commit.message = (f"{body}\n\n{trailer}").encode("utf-8")
    obj_store.add_object(commit)
    expected = bind.head_commit()
    swapped = bind._repo.refs.set_if_equals(
        b"HEAD", expected.encode("ascii") if expected else None, commit.id)
    if not swapped:
        raise gitbind.ConcurrentUpdate(
            "HEAD moved under a concurrent write; rebuild the merge and retry")
    return commit.id.decode("ascii")


def _ancestor_set(bind: gitbind.GitBinding, commit_hex: str) -> set[str]:
    seen: set[str] = set()
    stack = [commit_hex]
    while stack:
        c = stack.pop()
        if not c or c in seen:
            continue
        seen.add(c)
        try:
            parents = bind.commit_meta(c).get("parents") or []
        except Exception:  # noqa: BLE001
            parents = []
        for p in parents:
            if p and p not in seen:
                stack.append(p)
    return seen


def _merge_base(bind: gitbind.GitBinding, a: str, b: str) -> str | None:
    """Best-effort common ancestor of *a* and *b*.

    Walks *a*'s parent chain; returns the first commit that is also an ancestor
    of *b*. If *a* itself is an ancestor of *b*, returns *a* (already merged).
    """
    if not a or not b:
        return None
    if a == b:
        return a
    b_anc = _ancestor_set(bind, b)
    # Prefer a proper ancestor: walk parents of a first (skip a itself unless
    # a is already on b's history — fast-forward case).
    if a in b_anc:
        return a
    stack = []
    try:
        parents = bind.commit_meta(a).get("parents") or []
    except Exception:  # noqa: BLE001
        parents = []
    stack.extend(parents)
    seen: set[str] = {a}
    while stack:
        c = stack.pop(0)
        if not c or c in seen:
            continue
        seen.add(c)
        if c in b_anc:
            return c
        try:
            parents = bind.commit_meta(c).get("parents") or []
        except Exception:  # noqa: BLE001
            parents = []
        for p in parents:
            if p and p not in seen:
                stack.append(p)
    return None


# ---------------------------------------------------------------------------
# bootstrap
# ---------------------------------------------------------------------------

def ensure_default_branch(vault: Vault) -> dict[str, Any]:
    """Ensure ``main`` exists. Idempotent.

    Never advances ``main`` to HEAD when another branch is active — only seeds
    a missing tip, or keeps the *active* branch tip in sync with HEAD.
    """
    meta = _read_meta(vault)
    head = vault._bind.head_commit()
    branches_meta = meta.setdefault("branches", {})
    if DEFAULT_BRANCH not in branches_meta:
        branches_meta[DEFAULT_BRANCH] = {
            "name": DEFAULT_BRANCH,
            "created_at": _iso_now(),
            "from": None,
        }
    active = str(meta.get("active") or DEFAULT_BRANCH)
    if not meta.get("active"):
        meta["active"] = DEFAULT_BRANCH
        active = DEFAULT_BRANCH

    main_tip = _get_branch_tip(vault._bind, DEFAULT_BRANCH)
    if head and main_tip is None:
        # first seed only
        _set_branch_tip(vault._bind, DEFAULT_BRANCH, head)
    if head and active:
        # only the *active* branch tip tracks HEAD
        _set_branch_tip(vault._bind, active, head)

    _write_meta(vault, meta)
    try:
        vault.set_local_config({"active_branch": meta["active"]})
    except Exception:  # noqa: BLE001
        pass
    return meta


def active_branch(vault: Vault) -> str:
    meta = ensure_default_branch(vault)
    return str(meta.get("active") or DEFAULT_BRANCH)


def ai_vc_root_for(project_dir: str | Path, branch: str | None = None) -> Path:
    """Per-branch AI-VC store root under ``.aicadvault/ai_vc/<branch>/``."""
    b = branch or DEFAULT_BRANCH
    safe = "".join(c if (c.isalnum() or c in "-_.") else "_" for c in b) or DEFAULT_BRANCH
    p = Path(project_dir) / ".aicadvault" / "ai_vc" / safe
    p.mkdir(parents=True, exist_ok=True)
    return p


def bind_ai_vc_to_branch(vault: Vault, branch: str | None = None) -> Path:
    """Point the process AI-VC store at the (active) branch root. Returns root."""
    from services.plm import ai_vc

    b = branch or active_branch(vault)
    root = ai_vc_root_for(vault.project_dir, b)
    ai_vc.get_store(root)
    return root


# ---------------------------------------------------------------------------
# public ops
# ---------------------------------------------------------------------------

def list_branches(vault: Vault) -> dict[str, Any]:
    """Return ``{ok, active, branches:[{name, head, created_at, from, current}]}``."""
    meta = ensure_default_branch(vault)
    active = str(meta.get("active") or DEFAULT_BRANCH)
    # keep active tip synced with HEAD so saves advance the branch tip
    head = vault._bind.head_commit()
    if head and active:
        _set_branch_tip(vault._bind, active, head)
    out: list[dict[str, Any]] = []
    names = set(meta.get("branches", {}).keys()) or {DEFAULT_BRANCH}
    # also surface any refs that landed without meta (defensive)
    try:
        for k in vault._bind._repo.refs.keys():
            if isinstance(k, bytes) and k.startswith(_BRANCH_REF_PREFIX):
                names.add(k[len(_BRANCH_REF_PREFIX):].decode("utf-8", "replace"))
    except Exception:  # noqa: BLE001
        pass
    for name in sorted(names):
        info = (meta.get("branches") or {}).get(name) or {"name": name}
        tip = _get_branch_tip(vault._bind, name)
        out.append({
            "name": name,
            "head": tip,
            "created_at": info.get("created_at") or "",
            "from": info.get("from"),
            "current": name == active,
        })
    return {"ok": True, "active": active, "branches": out}

def branch_topology(vault: Vault) -> list[dict[str, Any]]:
    """Return branch tips and divergence relative to the active branch."""
    listed = list_branches(vault)
    active = listed["active"]
    active_tip = next(
        (b["head"] for b in listed["branches"] if b["name"] == active), None)
    active_anc = _ancestor_set(vault._bind, active_tip) if active_tip else set()
    out: list[dict[str, Any]] = []
    for branch in listed["branches"]:
        tip = branch["head"]
        tip_anc = _ancestor_set(vault._bind, tip) if tip else set()
        base = _merge_base(vault._bind, tip, active_tip) if tip and active_tip else None
        out.append({
            **branch,
            "ahead": len(tip_anc - active_anc),
            "behind": len(active_anc - tip_anc),
            "merge_base": base,
        })
    return out


def create_branch(
    vault: Vault,
    name: str,
    *,
    from_ref: str | None = None,
) -> dict[str, Any]:
    """Create a branch named *name* pointing at *from_ref* (name or commit) or HEAD.

    Params shape mirrors the RPC: ``from`` is accepted as *from_ref*.
    """
    name = _normalize_name(name)
    meta = ensure_default_branch(vault)
    if name in (meta.get("branches") or {}) or _get_branch_tip(vault._bind, name):
        raise VaultError("already_exists", f"a branch named {name!r} already exists")

    tip: str | None = None
    if from_ref:
        fr = str(from_ref).strip()
        # branch name?
        tip = _get_branch_tip(vault._bind, fr)
        if tip is None:
            # treat as commit id
            try:
                vault._bind.commit_meta(fr)
                tip = fr
            except Exception as e:  # noqa: BLE001
                raise VaultError(
                    "not_found",
                    f"starting point {fr!r} could not be found",
                ) from e
    else:
        tip = vault._bind.head_commit()
    if not tip:
        raise VaultError("not_found", "the project has no history to branch from yet")

    _set_branch_tip(vault._bind, name, tip)
    meta.setdefault("branches", {})[name] = {
        "name": name,
        "created_at": _iso_now(),
        "from": from_ref or meta.get("active") or DEFAULT_BRANCH,
    }
    _write_meta(vault, meta)
    # seed empty AI-VC root for the new branch (checkpoints stay per-branch)
    ai_vc_root_for(vault.project_dir, name)
    return {
        "ok": True,
        "name": name,
        "head": tip,
        "from": from_ref or meta.get("active") or DEFAULT_BRANCH,
        "created_at": meta["branches"][name]["created_at"],
    }


def switch_branch(vault: Vault, name: str, *, materialize: bool = True) -> dict[str, Any]:
    """Make *name* the active branch; optionally rebuild working files from its tip."""
    name = _normalize_name(name)
    meta = ensure_default_branch(vault)
    # flush current HEAD tip onto the outgoing active branch before leaving
    cur = str(meta.get("active") or DEFAULT_BRANCH)
    head = vault._bind.head_commit()
    if head and cur:
        _set_branch_tip(vault._bind, cur, head)

    tip = _get_branch_tip(vault._bind, name)
    if tip is None and name not in (meta.get("branches") or {}):
        raise VaultError("not_found", f"no branch named {name!r}")
    if tip is None:
        raise VaultError("not_found", f"branch {name!r} has no history yet")

    if name == cur:
        return {"ok": True, "name": name, "head": tip, "active": name, "saved": False}
    saved = False
    if materialize and head:
        saved = _save_unsaved(vault)
        head = vault._bind.head_commit()
        _set_branch_tip(vault._bind, cur, head)
        # Files first: if one cannot be written, the project stays on its branch.
        _put_working_files(vault, vault._bind.read_tree(tip), vault._bind.read_tree(head))

    _set_head_to(vault._bind, tip)
    meta["active"] = name
    if name not in meta.setdefault("branches", {}):
        meta["branches"][name] = {
            "name": name,
            "created_at": _iso_now(),
            "from": None,
        }
    _write_meta(vault, meta)
    try:
        vault.set_local_config({"active_branch": name})
    except Exception:  # noqa: BLE001
        pass

    # re-bind AI-VC store to the new branch
    try:
        bind_ai_vc_to_branch(vault, name)
    except Exception:  # noqa: BLE001
        pass

    return {"ok": True, "name": name, "head": tip, "active": name, "saved": saved}


def _start_branch_here(vault: Vault, name: str) -> dict[str, Any]:
    """Create *name* at the latest version and make it active, working files as they are."""
    made = create_branch(vault, name)
    return {**made, **switch_branch(vault, made["name"], materialize=False)}


def delete_branch(vault: Vault, name: str) -> dict[str, Any]:
    """Remove a branch whose versions are all part of another branch.

    A branch with versions of its own is refused: dropping its name would hide work
    that exists nowhere else, and history is never lost (contract §8.3).
    """
    name = _normalize_name(name)
    meta = ensure_default_branch(vault)
    tip = _get_branch_tip(vault._bind, name)
    if tip is None or (name not in (meta.get("branches") or {})
                       and _ref_key(name) not in vault._bind._repo.refs):
        raise VaultError("not_found", f"no branch named {name!r}")
    if name == DEFAULT_BRANCH:
        raise VaultError("invalid_mode", f"{DEFAULT_BRANCH} is the project's main line and stays")
    if name == str(meta.get("active")):
        raise VaultError("invalid_mode", f"switch to another branch before deleting {name}")
    kept: set[str] = set()
    for other in list_branches(vault)["branches"]:
        if other["name"] != name and other["head"]:
            kept |= _ancestor_set(vault._bind, other["head"])
    own = len(_ancestor_set(vault._bind, tip) - kept)
    if own:
        raise VaultError(
            "not_merged",
            f"{name} has {own} version{'s' if own != 1 else ''} that no other branch has. "
            "Merge it first, so that work is kept.")
    del vault._bind._repo.refs[_ref_key(name)]
    (meta.get("branches") or {}).pop(name, None)
    _write_meta(vault, meta)
    return {"ok": True, "name": name}


# ---------------------------------------------------------------------------
# working files
# ---------------------------------------------------------------------------

def _save_unsaved(vault: Vault) -> bool:
    """Save working changes as an automatic version; True when there were any."""
    m = vault.manifest()
    changes: dict[str, str] = {}
    dirty = vault._dirty_items(m, changes=changes)
    tracked = {it["path"] for it in m["items"]}
    new = any(p.relative_to(vault.project_dir).as_posix() not in tracked
              for p in vault._project_containers())
    # A deleted design counts; a deleted document is carried along by every save.
    gone = any(changes.get(it["item_id"]) == "D" and not it.get("doc_type") for it in m["items"])
    if not (dirty or new or gone):
        return False
    vault.save(hist.KIND_AUTO)
    return True


def _tree_manifest(tree: dict[str, bytes]) -> dict[str, Any]:
    raw = tree.get("manifest.json")
    return manifest_mod.loads_local(raw) if raw else {"items": []}


def _stored_files(item: dict[str, Any], tree: dict[str, bytes]) -> set[str]:
    """Project-relative paths *tree* holds content for, for one item."""
    prefix = snapshot.item_prefix(item["item_id"])
    store = doctypes.storage_form(item["doc_type"]) if item.get("doc_type") else "container"
    if store == "link":
        return set()
    if store == "tree":
        root = item["path"].rstrip("/") + "/"
        return {root + path[len(prefix) + 5:] for path in tree if path.startswith(prefix + "tree/")}
    marker = prefix + ("document.json" if store == "container" else "file/")
    return {item["path"]} if any(path.startswith(marker) for path in tree) else set()


def _write_working_files(vault: Vault, tree: dict[str, bytes], previous: dict[str, bytes]) -> None:
    root = vault.project_dir
    written: set[str] = set()
    before = {it["item_id"]: it for it in _tree_manifest(previous)["items"]}
    for it in _tree_manifest(tree)["items"]:
        files = _stored_files(it, tree)
        written |= files
        iid = it["item_id"]
        # An identical file is left alone, so a design that is open is not reloaded.
        if (iid in before and before[iid]["path"] == it["path"]
                and _item_content(tree, iid) == _item_content(previous, iid)
                and all(generic_snapshot.contained_path(root, rel).is_file() for rel in files)):
            continue
        if it.get("doc_type") and it["doc_type"] not in doctypes.CONTAINER_DOC_TYPES:
            generic_snapshot.materialize(it, tree, root)
        elif files:
            dest = generic_snapshot.contained_path(root, it["path"])
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(snapshot.reassemble_container(
                snapshot.read_item_from_tree(tree, iid)))
    # Compared without letter case: on Windows both spellings are the same file.
    keep = {rel.casefold() for rel in written}
    for it in before.values():
        for rel in _stored_files(it, previous):
            if rel.casefold() in keep:
                continue
            path = generic_snapshot.contained_path(root, rel)
            path.unlink(missing_ok=True)
            for parent in path.parents:
                if parent == root.resolve() or any(parent.iterdir()):
                    break
                parent.rmdir()


def _put_working_files(vault: Vault, tree: dict[str, bytes], previous: dict[str, bytes]) -> None:
    """Make the tracked working files those of *tree*; all of them or none.

    *previous* is what they hold now. Files of it that *tree* lacks are removed; files
    nobody tracks are never touched.
    """
    try:
        _write_working_files(vault, tree, previous)
    except OSError as exc:
        try:
            _write_working_files(vault, previous, tree)
        except OSError:
            pass
        raise VaultError(
            "write_failed",
            f"{Path(exc.filename).name if exc.filename else 'a file'} could not be written. "
            "Close it in other programs and try again.") from exc


# ---------------------------------------------------------------------------
# 3-way merge
# ---------------------------------------------------------------------------

def _as_doc(raw: bytes | None) -> dict[str, Any] | None:
    if raw is None:
        return None
    try:
        d = json.loads(raw.decode("utf-8"))
        return d if isinstance(d, dict) else None
    except Exception:  # noqa: BLE001
        return None


def _item_id(entry: Any) -> str | None:
    if not isinstance(entry, dict):
        return None
    for k in ("id", "feature_id", "uuid", "name"):
        v = entry.get(k)
        if v is not None and str(v) != "":
            return str(v)
    return None


def _canonical_entry(entry: Any) -> str:
    return json.dumps(entry, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def _index_by_id(items: list[Any]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for it in items or []:
        iid = _item_id(it)
        if iid is not None:
            out[iid] = it
    return out


def _list_keys_for_doc(doc: dict[str, Any]) -> tuple[str, ...]:
    schema = str(doc.get("schema") or "")
    head = schema.split("/", 1)[0]
    if head in ("aicad.pcb", "aicad.sch", "aicad.ecad"):
        return _LIST_KEYS_ECAD
    if head in ("aicad.asm",):
        return _LIST_KEYS_ASM
    if head in ("aicad.drawing",):
        return _LIST_KEYS_DRAWING
    if head in ("aicad.part", "aicad.cam"):
        return _LIST_KEYS_STEP
    # heuristic: prefer features, else nets/components
    keys: list[str] = []
    for k in _LIST_KEYS_STEP + _LIST_KEYS_ECAD + _LIST_KEYS_ASM + _LIST_KEYS_DRAWING:
        if k in doc and isinstance(doc.get(k), list) and k not in keys:
            keys.append(k)
    return tuple(keys) if keys else _LIST_KEYS_STEP


def merge_id_list(
    base_list: list[Any] | None,
    src_list: list[Any] | None,
    dst_list: list[Any] | None,
    *,
    path: str,
    kind: str,
) -> tuple[list[Any], list[dict[str, Any]]]:
    """Id-based 3-way merge of an ordered list of dicts with stable ids.

    Returns ``(merged_list, conflicts)``. Conflict when the same id was modified
    on both sides relative to base (and the two sides disagree).
    """
    base_list = list(base_list or [])
    src_list = list(src_list or [])
    dst_list = list(dst_list or [])
    base_i = _index_by_id(base_list)
    src_i = _index_by_id(src_list)
    dst_i = _index_by_id(dst_list)

    all_ids: list[str] = []
    seen: set[str] = set()
    # preserve dst order first (current branch), then src-only additions in src order
    for it in dst_list:
        iid = _item_id(it)
        if iid and iid not in seen:
            all_ids.append(iid)
            seen.add(iid)
    for it in src_list:
        iid = _item_id(it)
        if iid and iid not in seen:
            all_ids.append(iid)
            seen.add(iid)
    # base-only (deleted both sides already handled by absence)
    for it in base_list:
        iid = _item_id(it)
        if iid and iid not in seen:
            # present only in base → both deleted; skip
            pass

    merged: list[Any] = []
    conflicts: list[dict[str, Any]] = []

    for iid in all_ids:
        b = base_i.get(iid)
        s = src_i.get(iid)
        d = dst_i.get(iid)
        b_c = _canonical_entry(b) if b is not None else None
        s_c = _canonical_entry(s) if s is not None else None
        d_c = _canonical_entry(d) if d is not None else None

        if s is None and d is None:
            continue  # both deleted
        if s is None and d is not None:
            # src deleted; dst kept/modified
            if b is not None and d_c != b_c:
                # src deleted, dst modified → conflict
                conflicts.append({
                    "path": path,
                    "kind": kind,
                    "id": iid,
                    "reason": "deleted_src_modified_dst",
                    "base": b,
                    "src": None,
                    "dst": d,
                })
                merged.append(copy.deepcopy(d))  # keep dst, surface conflict
            elif b is not None and d_c == b_c:
                # src deleted, dst unchanged → take deletion
                pass
            else:
                # no base: dst-only addition, src never had it
                merged.append(copy.deepcopy(d))
            continue
        if d is None and s is not None:
            if b is not None and s_c != b_c:
                conflicts.append({
                    "path": path,
                    "kind": kind,
                    "id": iid,
                    "reason": "deleted_dst_modified_src",
                    "base": b,
                    "src": s,
                    "dst": None,
                })
                # keep src modification but flag
                merged.append(copy.deepcopy(s))
            elif b is not None and s_c == b_c:
                pass  # dst deleted, src unchanged → deletion wins
            else:
                merged.append(copy.deepcopy(s))  # src-only add
            continue

        # both present
        assert s is not None and d is not None
        if s_c == d_c:
            merged.append(copy.deepcopy(d))
            continue
        s_mod = b_c is None or s_c != b_c
        d_mod = b_c is None or d_c != b_c
        if s_mod and d_mod:
            conflicts.append({
                "path": path,
                "kind": kind,
                "id": iid,
                "reason": "both_modified",
                "base": b,
                "src": s,
                "dst": d,
            })
            # keep dst (active branch) value; conflict is structured for UI
            merged.append(copy.deepcopy(d))
        elif s_mod:
            merged.append(copy.deepcopy(s))
        else:
            merged.append(copy.deepcopy(d))

    return merged, conflicts


def _merge_field(base: Any, src: Any, dst: Any) -> tuple[Any, bool]:
    """3-way merge of one value; ``(value, clash)``. Objects merge key by key."""
    if src == dst or src == base:
        return copy.deepcopy(dst), False
    if dst == base:
        return copy.deepcopy(src), False
    if not (isinstance(src, dict) and isinstance(dst, dict)):
        return copy.deepcopy(dst), True
    known = base if isinstance(base, dict) else {}
    out: dict[str, Any] = {}
    clash = False
    for key in sorted(set(known) | set(src) | set(dst)):
        value, hit = _merge_field(known.get(key), src.get(key), dst.get(key))
        clash |= hit
        if value is not None or key in dst:
            out[key] = value
    return out, clash


# Lists whose ids count up (f1, f2, ...), so two branches hand out the same next one.
_COUNTED_LISTS = ("features", "components", "mates")
_COUNTED_ID = re.compile(r"([A-Za-z_]+)(\d+)")


def _separate_new_ids(base: dict[str, Any], src: dict[str, Any],
                      dst: dict[str, Any]) -> dict[str, Any]:
    """*src* with fresh ids for what it added under an id *dst* gave to something else.

    The engine refers to an element by exactly its id, so only whole strings are rewritten.
    When the id also appears inside a longer string its meaning is unknown: that element
    keeps its id, and the merge reports the clash.
    """
    def mentions(value: Any, pattern: re.Pattern[str]) -> bool:
        if isinstance(value, dict):
            return any(mentions(k, pattern) or mentions(v, pattern) for k, v in value.items())
        if isinstance(value, list):
            return any(mentions(v, pattern) for v in value)
        return isinstance(value, str) and pattern.search(value) is not None \
            and not pattern.fullmatch(value)

    fresh: dict[str, str] = {}
    for key in _COUNTED_LISTS:
        old, theirs, ours = (_index_by_id(doc.get(key) or []) for doc in (base, src, dst))
        taken = {*old, *theirs, *ours}
        for iid, entry in theirs.items():
            form = _COUNTED_ID.fullmatch(iid)
            if (not form or iid in old or iid not in ours
                    or _canonical_entry(entry) == _canonical_entry(ours[iid])
                    or mentions(src, re.compile(rf"(?<![A-Za-z0-9_]){iid}(?![0-9])"))):
                continue
            prefix = form.group(1)
            n = max(int(m.group(2)) for t in taken
                    if (m := _COUNTED_ID.fullmatch(t)) and m.group(1) == prefix) + 1
            fresh[iid] = f"{prefix}{n}"
            taken.add(fresh[iid])

    def renamed(value: Any) -> Any:
        if isinstance(value, dict):
            return {fresh.get(k, k): renamed(v) for k, v in value.items()}
        if isinstance(value, list):
            return [renamed(v) for v in value]
        return fresh.get(value, value) if isinstance(value, str) else value

    return renamed(src) if fresh else src


def merge_document(
    base_doc: dict[str, Any] | None,
    src_doc: dict[str, Any] | None,
    dst_doc: dict[str, Any] | None,
    *,
    path: str = "document.json",
) -> tuple[dict[str, Any] | None, list[dict[str, Any]]]:
    """3-way merge two document.json dicts. Returns (merged, conflicts)."""
    if src_doc is None and dst_doc is None:
        return None, []
    if src_doc is None:
        return copy.deepcopy(dst_doc), []
    if dst_doc is None:
        return copy.deepcopy(src_doc), []

    # whole-doc identical?
    if _canonical_entry(src_doc) == _canonical_entry(dst_doc):
        return copy.deepcopy(dst_doc), []

    base_doc = base_doc if isinstance(base_doc, dict) else {}
    src_doc = _separate_new_ids(base_doc, src_doc, dst_doc)
    # start from dst (active) and overlay id-list merges
    merged = copy.deepcopy(dst_doc)
    conflicts: list[dict[str, Any]] = []

    keys = _list_keys_for_doc(dst_doc if isinstance(dst_doc, dict) else src_doc)
    # also include keys present only on src
    for k in _list_keys_for_doc(src_doc):
        if k not in keys:
            keys = keys + (k,)

    any_list = False
    for key in keys:
        if key not in src_doc and key not in dst_doc and key not in base_doc:
            continue
        if not (isinstance(src_doc.get(key), list) or isinstance(dst_doc.get(key), list)
                or isinstance(base_doc.get(key), list)):
            continue
        any_list = True
        mlist, cfl = merge_id_list(
            base_doc.get(key) if isinstance(base_doc.get(key), list) else [],
            src_doc.get(key) if isinstance(src_doc.get(key), list) else [],
            dst_doc.get(key) if isinstance(dst_doc.get(key), list) else [],
            path=f"{path}:{key}",
            kind=key.rstrip("s") if key.endswith("s") else key,
        )
        merged[key] = mlist
        conflicts.extend(cfl)

    # scalar / non-list keys: take dst unless only src changed
    all_keys = set(base_doc) | set(src_doc) | set(dst_doc)
    for key in all_keys:
        if key in keys or key == "id":   # the document's own id is new each time it is opened
            continue
        b = base_doc.get(key)
        s = src_doc.get(key)
        d = dst_doc.get(key)
        if s == d:
            merged[key] = copy.deepcopy(d)
            continue
        value, clash = _merge_field(b, s, d)
        merged[key] = value
        if clash:
            conflicts.append({
                "path": f"{path}:{key}",
                "kind": "field",
                "id": key,
                "reason": "both_modified",
                "base": b,
                "src": s,
                "dst": d,
            })

    if not any_list and not keys:
        # pure binary-ish document with no known list keys — whole-doc conflict if both changed
        b_c = _canonical_entry(base_doc) if base_doc else None
        s_c = _canonical_entry(src_doc)
        d_c = _canonical_entry(dst_doc)
        if s_c != d_c and (b_c is None or (s_c != b_c and d_c != b_c)):
            conflicts.append({
                "path": path,
                "kind": "document",
                "id": None,
                "reason": "both_modified",
                "base": base_doc or None,
                "src": src_doc,
                "dst": dst_doc,
            })

    return merged, conflicts


def merge_blob(
    base: bytes | None,
    src: bytes | None,
    dst: bytes | None,
    *,
    path: str,
) -> tuple[bytes | None, list[dict[str, Any]]]:
    """Whole-file 3-way merge for binary/unknown blobs."""
    if src is None and dst is None:
        return None, []
    if src is None:
        return dst, []
    if dst is None:
        return src, []
    if src == dst:
        return dst, []
    s_mod = base is None or src != base
    d_mod = base is None or dst != base
    if s_mod and d_mod:
        return dst, [{
            "path": path,
            "kind": "binary",
            "id": None,
            "reason": "both_modified",
            "base_hash": _hash_hex(base) if base is not None else None,
            "src_hash": _hash_hex(src),
            "dst_hash": _hash_hex(dst),
        }]
    if s_mod:
        return src, []
    return dst, []


def _hash_hex(data: bytes) -> str:
    import hashlib
    return hashlib.sha256(data).hexdigest()



# Rewritten on every save, so two saves of anything differ here; never a clash.
_DERIVED = ("thumbnail.png", "extra/meta.json", "tree.index.json")


def _item_content(tree: dict[str, bytes], iid: str) -> dict[str, bytes]:
    """An item's stored content by path inside the item, without per-version notes."""
    prefix = snapshot.item_prefix(iid)
    return {path[len(prefix):]: data for path, data in tree.items() if path.startswith(prefix)
            and path[len(prefix):] not in ("meta.json", "summary.txt", "geometry.step")}


def _merge_item(iid: str, base: dict[str, bytes], src: dict[str, bytes],
                dst: dict[str, bytes]) -> tuple[dict[str, bytes], list[dict[str, Any]]]:
    """3-way merge of one item's content (see :func:`_item_content`)."""
    def authored(content: dict[str, bytes]) -> dict[str, bytes]:
        return {k: v for k, v in content.items() if k not in _DERIVED}

    b, s, d = authored(base), authored(src), authored(dst)
    if s == d or s == b:
        return dst, []
    if d == b:
        return src, []
    if not s or not d:   # deleted on one side, changed on the other: keep the work
        side = "src" if not s else "dst"
        other = "dst" if not s else "src"
        return (src or dst), [{
            "path": snapshot.item_prefix(iid), "kind": "item", "id": None,
            "reason": f"deleted_{side}_modified_{other}",
            "base_hash": None, "src_hash": None, "dst_hash": None}]
    prefix = snapshot.item_prefix(iid)
    out, conflicts = _merge_trees(*({prefix + k: v for k, v in t.items()} for t in (b, s, d)))
    merged = {k[len(prefix):]: v for k, v in out.items()}
    if "extra/meta.json" in dst:
        merged["extra/meta.json"] = dst["extra/meta.json"]
    if "tree.index.json" in dst:
        index = {**json.loads(src.get("tree.index.json", b"{}")),
                 **json.loads(dst["tree.index.json"])}
        names = {k[len("tree/"):] for k in merged if k.startswith("tree/")}
        index = {k: v for k, v in index.items() if v.get("skipped")}
        for name in names:
            data = merged["tree/" + name]
            index[name] = {"size": len(data), "sha": generic_snapshot._sha(data)}
        merged["tree.index.json"] = json.dumps(index, indent=2, sort_keys=True).encode("utf-8")
    # No picture: neither side's shows the combined design. It is drawn again when asked for.
    return merged, conflicts


def _merge_planning(path: str, base: bytes | None, src: bytes | None,
                    dst: bytes | None) -> bytes | None:
    """Tasks, issues and milestones merge by id; the later edit of one wins."""
    if src is None or dst is None or src == dst or src == base:
        return dst if dst is not None else src
    b, s, d = (json.loads(raw) if raw else {} for raw in (base, src, dst))
    out = dict(d)
    for key, rows in d.items():
        if not isinstance(rows, list):
            continue
        merged, conflicts = merge_id_list(b.get(key), s.get(key), rows, path=path, kind="plan")
        newer = {c["id"]: c["src"] for c in conflicts if c["src"] and c["dst"]
                 and str(c["src"].get("updated_at", "")) > str(c["dst"].get("updated_at", ""))}
        out[key] = [newer.get(str(row.get("id")), row) for row in merged]
    return json.dumps(out, indent=2, sort_keys=True).encode("utf-8")


def _beside(path: str, label: str) -> str:
    """``parts/Arm.step+`` -> ``parts/Arm (label).step+``."""
    folder, _, name = path.rpartition("/")
    stem, dot, suffix = name.partition(".")
    return f"{folder}/" * bool(folder) + f"{stem} ({label.replace('/', '-')}){dot}{suffix}"


def _merge_projects(
    base_tree: dict[str, bytes], src_tree: dict[str, bytes], dst_tree: dict[str, bytes],
    *, src_name: str, choices: dict[str, str],
) -> tuple[dict[str, bytes], list[dict[str, Any]], dict[str, list[dict[str, Any]]]]:
    """Merge two whole project snapshots.

    Returns ``(tree, open conflicts, conflicts by item)``; the last includes those
    *choices* settled. Per-version notes (``meta.json``/``summary.txt``) are left to
    the caller. An open conflict keeps dst's side.
    """
    base_m, src_m, dst_m = (_tree_manifest(t) for t in (base_tree, src_tree, dst_tree))
    base_i, src_i, dst_i = ({it["item_id"]: it for it in m["items"]}
                            for m in (base_m, src_m, dst_m))
    out: dict[str, bytes] = {}
    items: list[dict[str, Any]] = []
    unsettled: list[dict[str, Any]] = []
    by_item: dict[str, list[dict[str, Any]]] = {}

    for iid in [*dst_i, *(i for i in src_i if i not in dst_i)]:
        b, s, d = base_i.get(iid), src_i.get(iid), dst_i.get(iid)
        bc, sc, dc = (_item_content(t, iid) for t in (base_tree, src_tree, dst_tree))
        # No longer tracked on one side and untouched on the other: it goes.
        if (s is None and b is not None and dc == bc) or (d is None and b is not None and sc == bc):
            continue
        content, conflicts = _merge_item(iid, bc, sc if s else {}, dc if d else {})
        item = copy.deepcopy(d or s)
        if s and d:
            item, _ = _merge_field(b, s, d)
            revs = {rr["rev"]: rr for rr in [*(s.get("released_revs") or []),
                                            *(d.get("released_revs") or [])]}
            item["released_revs"] = [revs[k] for k in sorted(revs, key=lambda x: (len(x), x))]
            released = manifest_mod.LIFECYCLE_RELEASED
            if (not conflicts and content != dc and d["lifecycle"] == released
                    and item["lifecycle"] == released and item.get("rev") == d.get("rev")):
                # dst froze this revision; src's edit may not slip into it.
                content = dc
                conflicts = [{"path": snapshot.item_prefix(iid), "kind": "item", "id": None,
                              "reason": "released", "base_hash": None, "src_hash": None,
                              "dst_hash": None}]
        if conflicts:
            by_item[iid] = conflicts
            side = choices.get(iid)
            if side == "src":
                if not sc:
                    continue
                content = sc
                if d and d["lifecycle"] == manifest_mod.LIFECYCLE_RELEASED:
                    item["lifecycle"] = manifest_mod.LIFECYCLE_IN_WORK
            elif side == "dst":
                if not dc:
                    continue
                content = dc
            else:
                unsettled.extend(conflicts)
        items.append(item)
        out.update({snapshot.item_prefix(iid) + k: v for k, v in content.items()})

    # New files from src may want a name or a part number dst has given away meanwhile.
    merged_m, _ = _merge_field({**base_m, "items": []}, {**src_m, "items": []},
                               {**dst_m, "items": []})
    freezes = {(f.get("assembly_item"), f.get("rev")): f
               for f in [*(src_m.get("bom_freezes") or []), *(dst_m.get("bom_freezes") or [])]}
    merged_m["bom_freezes"] = list(freezes.values())
    merged_m["items"] = items
    paths = {it["path"].casefold() for it in items if it["item_id"] in dst_i}
    numbers = {it.get("part_number") for it in items if it["item_id"] in dst_i}
    for it in items:
        if it["item_id"] in dst_i:
            continue
        if it["path"].casefold() in paths:
            old = it["path"]
            it["path"] = _beside(old, src_name)
            stored = snapshot.item_prefix(it["item_id"]) + "file/"
            if (blob := out.pop(stored + old.rpartition("/")[2], None)) is not None:
                out[stored + it["path"].rpartition("/")[2]] = blob
        if it.get("part_number") in numbers:
            it["part_number"] = manifest_mod.next_part_number(merged_m)
        paths.add(it["path"].casefold())
        numbers.add(it.get("part_number"))

    for path in sorted({p for t in (base_tree, src_tree, dst_tree) for p in t}):
        if path.startswith("items/") or path == "manifest.json":
            continue
        trio = (base_tree.get(path), src_tree.get(path), dst_tree.get(path))
        blob = (_merge_planning(path, *trio) if path.startswith("planning/")
                else merge_blob(*trio, path=path)[0])
        if blob is not None:
            out[path] = blob
    out["manifest.json"] = manifest_mod.dumps(merged_m)
    return out, unsettled, by_item


def _merge_trees(
    base_tree: dict[str, bytes],
    src_tree: dict[str, bytes],
    dst_tree: dict[str, bytes],
) -> tuple[dict[str, bytes], list[dict[str, Any]]]:
    """Merge content path by path; document.json paths get semantic merge."""
    paths = set(base_tree) | set(src_tree) | set(dst_tree)
    out: dict[str, bytes] = {}
    conflicts: list[dict[str, Any]] = []

    for path in sorted(paths):
        b = base_tree.get(path)
        s = src_tree.get(path)
        d = dst_tree.get(path)
        if path.endswith("/document.json") or path == "document.json":
            bdoc = _as_doc(b)
            sdoc = _as_doc(s)
            ddoc = _as_doc(d)
            if sdoc is not None or ddoc is not None:
                merged_doc, cfl = merge_document(bdoc, sdoc, ddoc, path=path)
                conflicts.extend(cfl)
                if merged_doc is not None:
                    try:
                        from services.plm.canonical import canonical_dump
                        out[path] = canonical_dump(merged_doc).encode("utf-8")
                    except Exception:  # noqa: BLE001
                        out[path] = json.dumps(
                            merged_doc, sort_keys=True, separators=(",", ":"),
                            ensure_ascii=False,
                        ).encode("utf-8")
                continue
        # non-document: whole-file
        if s is None and d is None:
            continue
        if s is None:
            if d is not None:
                # src deleted
                if b is not None and d != b:
                    conflicts.append({
                        "path": path, "kind": "binary", "id": None,
                        "reason": "deleted_src_modified_dst",
                        "base_hash": _hash_hex(b),
                        "src_hash": None,
                        "dst_hash": _hash_hex(d),
                    })
                    out[path] = d
                elif b is not None and d == b:
                    pass  # deleted
                else:
                    out[path] = d
            continue
        if d is None:
            if b is not None and s != b:
                conflicts.append({
                    "path": path, "kind": "binary", "id": None,
                    "reason": "deleted_dst_modified_src",
                    "base_hash": _hash_hex(b),
                    "src_hash": _hash_hex(s),
                    "dst_hash": None,
                })
                out[path] = s
            elif b is not None and s == b:
                pass
            else:
                out[path] = s
            continue
        blob, cfl = merge_blob(b, s, d, path=path)
        conflicts.extend(cfl)
        if blob is not None:
            out[path] = blob
    return out, conflicts


def merge_branches(
    vault: Vault,
    src: str,
    dst: str = "",
    *,
    message: str = "",
    preview: bool = False,
    choices: dict[str, str] | None = None,
) -> dict[str, Any]:
    """Merge *src* into *dst* (default: the branch being worked on).

    ``changes`` lists what the merge brings to each file and ``conflict_items`` the
    files both branches changed in the same place. ``preview`` returns those and
    changes nothing. ``choices`` settles a file for ``src`` or ``dst``; one left open
    keeps dst's side and stays in ``conflicts`` (never silent).
    """
    src = _normalize_name(src)
    meta = ensure_default_branch(vault)
    active = str(meta.get("active") or DEFAULT_BRANCH)
    dst = _normalize_name(dst or active)
    for iid, side in (choices or {}).items():
        if side not in ("src", "dst"):
            raise VaultError("invalid_mode", f"unknown choice {side!r} for {iid}")

    src_tip = _get_branch_tip(vault._bind, src)
    dst_tip = _get_branch_tip(vault._bind, dst)
    if not src_tip:
        raise VaultError("not_found", f"no branch named {src!r}")
    if not dst_tip:
        raise VaultError("not_found", f"no branch named {dst!r}")

    result: dict[str, Any] = {
        "ok": True, "src": src, "dst": dst, "commit": dst_tip, "base": None, "conflicts": [],
        "conflict_count": 0, "already_up_to_date": False, "changes": [], "conflict_items": [],
        "saved": False, "preview": bool(preview),
    }
    base = _merge_base(vault._bind, src_tip, dst_tip)
    if base == src_tip:
        return {**result, "base": base, "already_up_to_date": True}

    if dst == active and not preview and _save_unsaved(vault):
        result["saved"] = True
        dst_tip = vault._bind.head_commit()
        _set_branch_tip(vault._bind, dst, dst_tip)

    base_tree = vault._bind.read_tree(base) if base else {}
    src_tree = vault._bind.read_tree(src_tip)
    dst_tree = vault._bind.read_tree(dst_tip)
    merged_tree, conflicts, by_item = _merge_projects(
        base_tree, src_tree, dst_tree, src_name=src, choices=choices or {})

    described = vault.describe_changes(merged_tree, dst_tree)
    result.update({
        "base": base,
        "conflicts": conflicts,
        "conflict_count": len(conflicts),
        "changes": [row for row in described if row["change"]],
    })
    known = {it["item_id"]: it for t in (src_tree, dst_tree) for it in _tree_manifest(t)["items"]}
    for iid, found in by_item.items():
        parts = [c.get("dst") or c.get("src") or {} for c in found]
        names = [str(p.get("name") or c["id"]) if isinstance(p, dict) else str(c["id"])
                 for p, c in zip(parts, found) if c.get("id")]
        result["conflict_items"].append({
            "item_id": iid, "path": known[iid]["path"], "kind": known[iid]["kind"],
            "doc_type": known[iid].get("doc_type") or "", "reason": found[0]["reason"],
            "parts": list(dict.fromkeys(names)), "choice": (choices or {}).get(iid, ""),
        })
    if preview:
        return result

    author = _user_author()
    msg = message or f"Merged {src} into {dst}"
    if conflicts:
        msg = f"{msg} ({len(conflicts)} conflict{'s' if len(conflicts) != 1 else ''})"
    records = {it["item_id"]: it for it in _tree_manifest(merged_tree)["items"]}
    for row in described:
        if row["change"] == "D":
            continue
        it, prefix = records[row["item_id"]], snapshot.item_prefix(row["item_id"])
        merged_tree[prefix + "summary.txt"] = row["summary"].encode("utf-8")
        merged_tree[prefix + "meta.json"] = hist.make_meta(
            item_id=row["item_id"], entry_kind=hist.KIND_MERGE, authored_at=_iso_now(),
            author_kind=author.get("kind", "user"), author_id=author["id"],
            author_display=author["display"], message=msg, doc_uuid=it.get("doc_uuid", ""),
            rev=it.get("rev"), lifecycle=it["lifecycle"])
    emeta = gitbind.EntryMeta(
        kind=hist.KIND_MERGE,
        message=msg,
        author_name=author["display"],
        author_email=f'{author["id"]}@aicad.local',
    )
    if dst == active:
        _put_working_files(vault, merged_tree, dst_tree)
        commit = _commit_with_parents(vault._bind, merged_tree, emeta, [dst_tip, src_tip])
    else:
        # Commit on top of dst, then put HEAD back where the user is working.
        here = vault._bind.head_commit()
        _set_head_to(vault._bind, dst_tip)
        try:
            commit = _commit_with_parents(vault._bind, merged_tree, emeta, [dst_tip, src_tip])
        finally:
            _set_head_to(vault._bind, here or dst_tip)
    _set_branch_tip(vault._bind, dst, commit)
    return {**result, "commit": commit}


# ---------------------------------------------------------------------------
# Vault-facing convenience (used by RPCs)
# ---------------------------------------------------------------------------

def branch_create(project_dir: str | Path, name: str, from_ref: str | None = None,
                  *, switch: bool = False) -> dict[str, Any]:
    """Create a branch and, with *switch*, go straight to work on it."""
    v = Vault.open(project_dir)
    try:
        if switch and not from_ref:
            # Unsaved work belongs to the new branch; starting there must not save it here.
            return _start_branch_here(v, name)
        made = create_branch(v, name, from_ref=from_ref)
        return {**made, **switch_branch(v, made["name"])} if switch else made
    finally:
        v.close()


def branch_delete(project_dir: str | Path, name: str) -> dict[str, Any]:
    v = Vault.open(project_dir)
    try:
        return delete_branch(v, name)
    finally:
        v.close()


def branch_list(project_dir: str | Path) -> dict[str, Any]:
    v = Vault.open(project_dir)
    try:
        return list_branches(v)
    finally:
        v.close()


def branch_switch(project_dir: str | Path, name: str) -> dict[str, Any]:
    v = Vault.open(project_dir)
    try:
        return switch_branch(v, name)
    finally:
        v.close()


def branch_merge(
    project_dir: str | Path, src: str, dst: str = "", *, message: str = "",
    preview: bool = False, choices: dict[str, str] | None = None,
) -> dict[str, Any]:
    v = Vault.open(project_dir)
    try:
        return merge_branches(v, src, dst, message=message, preview=preview, choices=choices)
    finally:
        v.close()

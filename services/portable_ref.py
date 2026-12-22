"""File references a saved file makes to another, read and written the same way on every OS.

The Python side of core/util/portable_ref.h (contracts/doc_ops.md §45). Written: '/'
separators, relative to the referring file's folder when they share a folder below the
filesystem root or drive, else absolute. Read: either separator, another OS's absolute
path, a letter-case change and a moved project folder.
"""

from __future__ import annotations

import os
import re

_DRIVE = re.compile(r"^[A-Za-z]:")


def portable(text: str) -> str:
    """The reference with '/' separators."""
    return text.replace("\\", "/")


def is_absolute(text: str) -> bool:
    """True for an absolute path written on any OS: '/…', 'C:…', '\\\\server\\share…'."""
    t = portable(text)
    return t.startswith("/") or bool(_DRIVE.match(t))


def network_share(text: str) -> str:
    """The "server/share" a path names, lower case; "?" for a device path; "" for any other."""
    t = portable(text).lower()
    if t.startswith("/??/"):
        t = "//?/" + t[4:]
    if not t.startswith("//"):
        return ""
    names = [p for p in t.split("/") if p]
    if names[:1] in (["?"], ["."]):
        if names[1:2] != ["unc"]:
            return "?"
        names = names[2:]
    return "/".join((names + ["", ""])[:2])


def network_refused(stored: str, base_dir: str) -> bool:
    """True for a reference, stored in a file of ``base_dir``, that must not be looked at:
    opening a network path makes Windows sign in to the server it names, so only the share
    the referring file is on is followed."""
    share = network_share(stored)
    return bool(share) and (share == "?" or share != network_share(base_dir))


def _parts(text: str) -> list[str]:
    t = portable(text)
    if t.startswith("//"):
        t = "/".join(t.lstrip("/").split("/")[2:])  # drop server/share
    elif _DRIVE.match(t):
        t = t[2:]
    return [p for p in t.split("/") if p and p != "."]


def to_ref(target: str, base_dir: str) -> str:
    """How a file in ``base_dir`` stores a reference to ``target``."""
    target = os.path.abspath(target)
    base_dir = os.path.abspath(base_dir)
    try:
        rel = os.path.relpath(target, base_dir)
    except ValueError:  # another drive
        return portable(target)
    up = sum(1 for p in rel.split(os.sep) if p == "..")
    depth = len([p for p in os.path.splitdrive(base_dir)[1].split(os.sep) if p])
    if up < depth:
        return portable(rel)
    return portable(target)


def _join_ignoring_case(folder: str, parts: list[str]) -> str | None:
    at = folder
    for part in parts:
        if part == "..":
            at = os.path.dirname(at)
            continue
        exact = os.path.join(at, part)
        if os.path.exists(exact):
            at = exact
            continue
        try:
            matches = [n for n in os.listdir(at) if n.lower() == part.lower()]
        except OSError:
            return None
        if len(matches) != 1:
            return None
        at = os.path.join(at, matches[0])
    return at


def resolve(stored: str, base_dir: str) -> str | None:
    """The existing file ``stored`` names from ``base_dir``, or None."""
    if not stored:
        return None
    text = portable(stored)
    parts = _parts(text)
    if not parts:
        return None
    if not is_absolute(text):
        direct = os.path.normpath(os.path.join(base_dir, *parts))
        if os.path.isfile(direct):
            return direct
        hit = _join_ignoring_case(base_dir, parts)
        if hit and os.path.isfile(hit):
            return hit
    elif not network_refused(stored, base_dir) and os.path.isfile(stored):
        return stored
    # Moved with its project: the stored path's tails against base_dir and its ancestors.
    tail = [p for p in parts if p != ".."]
    folder = os.path.normpath(os.path.abspath(base_dir))
    for level in range(8):
        shortest = 1 if level == 0 else 2
        for n in range(len(tail), shortest - 1, -1):
            hit = _join_ignoring_case(folder, tail[len(tail) - n:])
            if hit and os.path.isfile(hit):
                return hit
        parent = os.path.dirname(folder)
        if parent == folder:
            break
        folder = parent
    return None


def names_file(stored: str, base_dir: str, actual: str) -> bool:
    """True when ``stored``, read from ``base_dir``, names the file ``actual``."""
    found = resolve(stored, base_dir)
    if not found or not actual:
        return False
    try:
        return os.path.samefile(found, actual)
    except OSError:
        return os.path.realpath(found) == os.path.realpath(actual)

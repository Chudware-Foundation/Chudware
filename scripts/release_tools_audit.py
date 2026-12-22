#!/usr/bin/env python3
"""release_tools_audit — a release never leaves a dependency for the user to find.

AGENTS.md, "Releases: one-click install, everything included": whoever installs Chudware gets
every program its features need, set up during the install. This gate holds the code to it.
Every program the shipped code looks up by name must be one of:

  * installed by setup: a ``commands`` entry in services/installer/tools.lock.json;
  * listed in scripts/release_tools.json under ``not_needed``, with the reason no user ever
    misses it (part of the OS, part of the payload, or a fallback for something that ships);
  * listed there under ``gaps``: a known breach of the rule, with what closes it.

A new outside program therefore fails here until setup installs it. Both lists are exact: an
entry whose program is no longer looked up, or that setup now installs, fails as stale, so the
gap list can only shrink truthfully. The lock file's entries are checked too.

Usage: python scripts/release_tools_audit.py     # exit 0 clean, 1 violations. Stdlib only.
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
LOCK = REPO / "services/installer/tools.lock.json"
LISTS = REPO / "scripts/release_tools.json"
ROOTS = (("services", "*.py"), ("core", "*.cpp"), ("host/src", "*.cpp"))
LOOKUP = re.compile(r"""(?<![A-Za-z0-9_])which\(\s*(["'])([^"'{}]+)\1""")
REQUIRED = ("name", "title", "platform", "version", "license", "source", "url", "sha256", "size",
            "unpacked", "archive", "bin", "check", "check_ok", "commands", "feature")


def looked_up(root: Path = REPO) -> dict[str, str]:
    """Program name -> the first place the shipped code looks it up."""
    found: dict[str, str] = {}
    for folder, pattern in ROOTS:
        for path in sorted((root / folder).rglob(pattern)):
            relative = path.relative_to(root)
            if path.name.startswith("test_") or {"tests", "node_modules"} & set(relative.parts):
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for match in LOOKUP.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                found.setdefault(match[2].removesuffix(".exe"), f"{relative.as_posix()}:{line}")
    return found


def lock_errors(tools: list[dict]) -> list[str]:
    errors = []
    for tool in tools:
        name = tool.get("name", "?")
        # No commands: setup's own unpacker, or a source tree (data) such as an SDK, which no
        # code looks up on PATH. A source tree has no folder for PATH either.
        may_be_empty = {"commands", "bin"} if tool.get("data") else {"commands"}
        missing = [key for key in REQUIRED
                   if tool.get(key) in (None, "", []) and not (tool.get(key) == [] and key in may_be_empty)]
        if missing:
            errors.append(f"tools.lock.json: {name} has no {', '.join(missing)}")
            continue
        if not re.fullmatch(r"[0-9a-f]{64}", tool["sha256"]):
            errors.append(f"tools.lock.json: {name} has no valid sha256")
        for key in ("url", "source"):
            if not tool[key].startswith("https://"):
                errors.append(f"tools.lock.json: {name} {key} is not https")
        for part in tool.get("also", ()):
            if (not re.fullmatch(r"[0-9a-f]{64}", part.get("sha256", "")) or not part.get("size")
                    or not part.get("url", "").startswith("https://")):
                errors.append(f"tools.lock.json: {name} has a library without an https url, sha256 and size")
    return errors


def audit(found: dict[str, str], tools: list[dict], lists: dict) -> list[str]:
    errors = lock_errors(tools)
    shipped = {command for tool in tools for command in tool.get("commands", ())}
    # Looked up through a variable, so the scan cannot see them; kept by hand.
    used = set(found) | set(lists["computed"])
    explained = {**lists["not_needed"], **lists["gaps"]}
    for name in sorted(used - shipped - set(explained)):
        errors.append(f"{found.get(name, 'scripts/release_tools.json computed')}: the app uses {name!r}, but no "
                      "release installs it. Add it to services/installer/tools.lock.json (AGENTS.md, \"Releases\").")
    for name, reason in sorted(explained.items()):
        if not str(reason).strip():
            errors.append(f"scripts/release_tools.json: {name} needs a reason")
        if name not in used:
            errors.append(f"scripts/release_tools.json: {name} is stale; the app no longer looks it up")
        if name in shipped:
            errors.append(f"scripts/release_tools.json: {name} is stale; setup installs it now")
    return errors


def main() -> int:
    lists = json.loads(LISTS.read_text(encoding="utf-8"))
    tools = json.loads(LOCK.read_text(encoding="utf-8"))["tools"]
    found = looked_up()
    errors = audit(found, tools, lists)
    for error in errors:
        print(error)
    print(f"release_tools_audit: {len(tools)} programs installed by setup, {len(lists['gaps'])} known gaps, "
          f"{len(errors)} violations")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())

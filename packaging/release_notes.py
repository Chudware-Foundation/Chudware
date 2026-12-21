#!/usr/bin/env python3
"""Write a GitHub Release's notes: highlights first, the long lists folded away.

The release workflow writes the download and code-signing section; this adds the rest:

- **Highlights:** the "Release note" line of each pull request in the release
  (`.github/PULL_REQUEST_TEMPLATE.md`), at most six. A PR whose note is "None" or
  missing adds nothing.
- **UI changes: before / after:** a collapsed block with the screenshots the PRs link
  from the `pr-media` branch (AGENTS.md, "Show visible changes").
- **What's changed:** GitHub's generated list of pull requests, collapsed.

    python packaging/release_notes.py --repo OWNER/NAME --tag v0.3.6 \\
        --header notes-header.md --output notes.md

Needs `gh` signed in with read access to the repository.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
from pathlib import Path

MAX_HIGHLIGHTS = 6
MAX_IMAGES_PER_PR = 4

_PR_URL = re.compile(r"/pull/(\d+)\s*$")
_NONE = {"none", "n/a", "na", "-", "no"}


def collapse_changelog(generated: str) -> tuple[str, list[int]]:
    """Fold GitHub's generated notes into a <details> block.

    Returns the new text and the PR numbers it lists, in its order. The "Full
    Changelog" link stays outside the block. Text without a "What's Changed"
    heading is returned unchanged.
    """
    lines = generated.strip().splitlines()
    start = next((i for i, l in enumerate(lines) if l.strip().lower() == "## what's changed"), None)
    if start is None:
        return generated.strip(), []
    end = next((i for i in range(start + 1, len(lines)) if lines[i].startswith("**Full Changelog**")), len(lines))
    inner = lines[start + 1:end]
    while inner and not inner[-1].strip():
        inner.pop()
    own = next((i for i, l in enumerate(inner) if l.startswith("## ")), len(inner))  # e.g. New Contributors
    count = sum(1 for l in inner[:own] if l.startswith("* "))
    prs = [int(m.group(1)) for l in inner[:own] if l.startswith("* ") and (m := _PR_URL.search(l))]
    noun = "pull request" if count == 1 else "pull requests"
    block = [f"<details><summary>What's changed ({count} {noun})</summary>", "", *inner, "", "</details>"]
    out = lines[:start] + block
    if end < len(lines):
        out += ["", *lines[end:]]
    return "\n".join(out).strip(), prs


def _section(body: str, heading: str) -> str:
    m = re.search(rf"^##+\s*{heading}\s*$(.*?)(?=^##+\s|\Z)", body or "", re.M | re.S | re.I)
    return re.sub(r"<!--.*?-->", "", m.group(1), flags=re.S) if m else ""


def release_note(body: str) -> str | None:
    """The PR's one-line "Release note", or None when it has none."""
    for line in _section(body, "release note").splitlines():
        line = line.strip().lstrip("-* ").strip()
        if line:
            return None if line.lower().rstrip(".") in _NONE else line
    return None


def ui_images(body: str, repo: str) -> list[str]:
    """Markdown images the PR links from a pinned commit of this repository."""
    pattern = re.compile(
        r"!\[[^\]]*\]\(https://raw\.githubusercontent\.com/" + re.escape(repo) + r"/[0-9a-f]{40}/[^)\s]+\)")
    seen: list[str] = []
    for m in pattern.finditer(body or ""):
        if m.group(0) not in seen:
            seen.append(m.group(0))
    return seen[:MAX_IMAGES_PER_PR]


def ui_block(prs: list[tuple[int, str, str]], repo: str) -> str:
    """The collapsed before/after block, or "" when no PR links a screenshot."""
    parts = []
    for number, title, body in prs:
        images = ui_images(body, repo)
        if images:
            parts += [f"**{title}** (#{number})", "", *images, ""]
    if not parts:
        return ""
    return "\n".join(["<details><summary>UI changes: before / after</summary>", "", *parts, "</details>"])


def build(header: str, generated: str, prs: dict[int, tuple[str, str]], repo: str) -> str:
    changelog, order = collapse_changelog(generated)
    listed = [(n, *prs[n]) for n in order if n in prs]
    notes = [note for _, _, body in listed if (note := release_note(body))][:MAX_HIGHLIGHTS]
    out = []
    if notes:
        out += ["## Highlights", "", *(f"- {n}" for n in notes), ""]
    out += [header.strip(), ""]
    if ui := ui_block(listed, repo):
        out += [ui, ""]
    out.append(changelog)
    return "\n".join(out).strip() + "\n"


def _gh(*args: str) -> dict:
    return json.loads(subprocess.run(["gh", "api", *args], check=True, capture_output=True, text=True).stdout)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--header", type=Path, required=True, help="download and code-signing section")
    ap.add_argument("--output", type=Path, required=True)
    args = ap.parse_args()

    generated = _gh(f"repos/{args.repo}/releases/generate-notes", "-f", f"tag_name={args.tag}")["body"]
    _, order = collapse_changelog(generated)
    prs = {}
    for n in order:
        pr = _gh(f"repos/{args.repo}/pulls/{n}")
        prs[n] = (pr["title"], pr.get("body") or "")
    args.output.write_text(build(args.header.read_text(encoding="utf-8"), generated, prs, args.repo),
                           encoding="utf-8")


if __name__ == "__main__":
    main()

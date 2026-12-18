#!/usr/bin/env python3
"""Show where an in-app agent conversation's context window goes.

Reads an OMP session journal (``<Sessions>/<scope>/<stamp>_<id>.jsonl``) and
prints, for its active branch, the context the provider was sent:

* the fixed part (system prompt and tool schemas, from each assistant
  message's ``contextSnapshot``);
* what each step added: the assistant's own output (split into thinking and
  the visible text/tool calls) and the tool results, images and reminders
  that followed it;
* totals per tool and per category, and the growth per refinement pass.

Token counts come from the provider's ``usage`` on every assistant message, so
the per-step growth is exact. Splitting one step's growth between its parts
uses estimates (text by characters, images by pixels when the image files are
found in the journal's ``.blobs`` store), scaled so they add up to the exact
growth. Images are counted as Anthropic does: width*height/750 after the
image is fitted inside 1568 px.

Usage::

    python tools/agent_context_audit.py SESSION.jsonl [--steps] [--pass-tool save_part]
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from collections import defaultdict
from pathlib import Path
from typing import Any, Iterable

BLOB_PREFIX = "blob:sha256:"
CHARS_PER_TOKEN = 3.6  # Starting estimate; each step is rescaled to its exact growth.


def _load(path: Path) -> list[dict[str, Any]]:
    rows = []
    with path.open(encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if line:
                rows.append(json.loads(line))
    return rows


def _active_branch(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """The entries from the root to the last entry, following ``parentId``."""
    by_id = {r["id"]: r for r in rows if isinstance(r.get("id"), str)}
    leaf = next((r for r in reversed(rows) if isinstance(r.get("id"), str)), None)
    chain = []
    seen: set[str] = set()
    while leaf is not None and leaf["id"] not in seen:
        seen.add(leaf["id"])
        chain.append(leaf)
        parent = leaf.get("parentId")
        leaf = by_id.get(parent) if isinstance(parent, str) else None
    return list(reversed(chain))


def _image_size(data: str, blob_dir: Path | None) -> tuple[int, int] | None:
    raw = None
    if data.startswith(BLOB_PREFIX) and blob_dir is not None:
        p = blob_dir / data[len(BLOB_PREFIX):]
        if p.is_file():
            raw = p.read_bytes()[:64 * 1024]
    elif not data.startswith(BLOB_PREFIX):
        import base64
        try:
            raw = base64.b64decode(data[:90000] + "=" * (-len(data[:90000]) % 4))
        except ValueError:
            raw = None
    if not raw:
        return None
    if raw[:8] == b"\x89PNG\r\n\x1a\n":
        return struct.unpack(">II", raw[16:24])
    if raw[:2] == b"\xff\xd8":
        i = 2
        while i + 9 < len(raw):
            if raw[i] != 0xFF:
                i += 1
                continue
            marker = raw[i + 1]
            seg = struct.unpack(">H", raw[i + 2:i + 4])[0]
            if 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
                h, w = struct.unpack(">HH", raw[i + 5:i + 9])
                return w, h
            i += 2 + seg
        return None
    if raw[:4] == b"RIFF" and raw[8:12] == b"WEBP":
        chunk = raw[12:16]
        if chunk == b"VP8X":
            w = 1 + int.from_bytes(raw[24:27], "little")
            h = 1 + int.from_bytes(raw[27:30], "little")
            return w, h
        if chunk == b"VP8 ":
            w, h = struct.unpack("<HH", raw[26:30])
            return w & 0x3FFF, h & 0x3FFF
        if chunk == b"VP8L":
            b = raw[21:25]
            w = 1 + (((b[1] & 0x3F) << 8) | b[0])
            h = 1 + (((b[3] & 0xF) << 10) | (b[2] << 2) | ((b[1] & 0xC0) >> 6))
            return w, h
    return None


def image_tokens(size: tuple[int, int] | None) -> int:
    """Anthropic's estimate: pixels/750 after fitting the long side in 1568 px."""
    if size is None:
        return 1100  # An unknown image: about a 1000x800 render.
    w, h = size
    scale = min(1.0, 1568 / max(w, h))
    return max(1, round(w * scale * h * scale / 750))


def _text_of(block: dict[str, Any]) -> str:
    kind = block.get("type")
    if kind == "text":
        return block.get("text") or ""
    if kind == "thinking":
        return block.get("thinking") or ""
    if kind == "toolCall":
        return (block.get("name") or "") + json.dumps(block.get("arguments"), ensure_ascii=False)
    return ""


class Part:
    __slots__ = ("category", "tool", "est", "tokens", "images", "entry")

    def __init__(self, category: str, tool: str, est: float, images: list | None = None):
        self.category = category
        self.tool = tool
        self.est = est
        self.tokens = 0.0
        self.images = images or []
        self.entry = ""  # The journal entry id the part came from.


def _message_parts(entry: dict[str, Any], blob_dir: Path | None) -> list[Part]:
    """Context parts one non-assistant entry adds, with rough token estimates."""
    if entry.get("type") == "custom_message":
        content = entry.get("content")
        text = content if isinstance(content, str) else json.dumps(content)
        return [Part("reminders", entry.get("customType") or "custom", len(text) / CHARS_PER_TOKEN)]
    if entry.get("type") != "message":
        return []
    msg = entry["message"]
    role = msg.get("role")
    content = msg.get("content")
    if isinstance(content, str):
        content = [{"type": "text", "text": content}]
    tool = msg.get("toolName") or role or "?"
    category = {"toolResult": "tool_text", "user": "user", "bashExecution": "tool_text"}.get(role, role or "?")
    parts: list[Part] = []
    text = 0
    for block in content or ():
        if not isinstance(block, dict):
            continue
        if block.get("type") == "image":
            size = _image_size(block.get("data") or "", blob_dir)
            parts.append(Part("images", tool, image_tokens(size), [size]))
        else:
            text += len(_text_of(block))
    if role == "bashExecution":
        text += len(str(msg.get("command", ""))) + len(str(msg.get("output", "")))
    parts.append(Part(category, tool, text / CHARS_PER_TOKEN + 4))
    return parts


def audit(path: Path, pass_tool: str | None = None) -> dict[str, Any]:
    rows = _load(path)
    branch = _active_branch(rows)
    blob_dir = path.parent / ".blobs"
    blob_dir = blob_dir if blob_dir.is_dir() else None

    steps: list[dict[str, Any]] = []
    pending: list[Part] = []
    prev: dict[str, Any] | None = None
    first_prompt = None
    fixed = {}
    for entry in branch:
        if entry.get("type") == "message" and entry["message"].get("role") == "assistant":
            msg = entry["message"]
            usage = msg.get("usage") or {}
            prompt = int(usage.get("input", 0)) + int(usage.get("cacheRead", 0)) + int(usage.get("cacheWrite", 0))
            snap = msg.get("contextSnapshot") or {}
            if not fixed and snap:
                fixed = {"system_and_tools": int(snap.get("nonMessageTokens", 0)),
                         "tool_schemas": int(snap.get("toolSchemaTokens", 0))}
            epoch = snap.get("compactionEpoch", 0)
            if prev is None:
                first_prompt = prompt
                head = [p for p in pending]
                # Everything before the first reply is the fixed part plus the opening messages.
                opening = prompt - fixed.get("system_and_tools", 0)
                _scale(head, opening)
                steps.append({"index": 0, "prompt": prompt, "added": opening, "parts": head,
                              "epoch": epoch, "tools": [], "ts": entry.get("timestamp")})
            else:
                added = prompt - prev["prompt"]
                parts = prev["own"] + pending
                if epoch != prev["epoch"] or added < 0:
                    steps.append({"index": len(steps), "prompt": prompt, "added": added, "parts": [],
                                  "epoch": epoch, "tools": [], "compacted": True, "ts": entry.get("timestamp")})
                else:
                    _scale(parts, added, exact=("thinking", "assistant_out"))
                    steps.append({"index": len(steps), "prompt": prompt, "added": added, "parts": parts,
                                  "epoch": epoch, "tools": prev["calls"], "ts": entry.get("timestamp")})
            output = int(usage.get("output", 0))
            reasoning = int(usage.get("reasoningTokens", 0) or 0)
            think_chars = sum(len(b.get("thinking") or "") for b in msg.get("content", []) if b.get("type") == "thinking")
            rest_chars = sum(len(_text_of(b)) for b in msg.get("content", []) if b.get("type") != "thinking")
            own = []
            if think_chars or reasoning:
                own.append(Part("thinking", "assistant", reasoning or think_chars / CHARS_PER_TOKEN))
            own.append(Part("assistant_out", "assistant", output - reasoning if output else rest_chars / CHARS_PER_TOKEN))
            calls = [b.get("name") for b in msg.get("content", []) if b.get("type") == "toolCall"]
            prev = {"prompt": prompt, "own": own, "epoch": epoch, "calls": calls,
                    "output": output, "reasoning": reasoning}
            pending = []
        else:
            for part in _message_parts(entry, blob_dir):
                part.entry = str(entry.get("id") or "")
                pending.append(part)

    return {"path": str(path), "fixed": fixed, "first_prompt": first_prompt, "steps": steps,
            "final_prompt": steps[-1]["prompt"] if steps else 0,
            "last_output": prev["output"] if prev else 0, "pass_tool": pass_tool}


def _scale(parts: list[Part], total: float, exact: Iterable[str] = ()) -> None:
    """Share ``total`` between ``parts``: exact categories keep their count, the rest is scaled.

    The assistant's own output (thinking and visible output) is known exactly from
    ``usage.output``; tool results, images and reminders share what is left.
    """
    exact = set(exact)
    fixed = [p for p in parts if p.category in exact]
    rest = [p for p in parts if p.category not in exact]
    known = sum(p.est for p in fixed)
    if known > total:  # The provider dropped some of it (e.g. old thinking): scale it all.
        fixed, rest = [], parts
        known = 0.0
    for p in fixed:
        p.tokens = p.est
    est = sum(p.est for p in rest)
    left = max(total - known, 0.0)
    factor = (left / est) if est > 0 else 0.0
    for p in rest:
        p.tokens = p.est * factor


def summarize(result: dict[str, Any], show_steps: bool, pass_tool: str | None, out=None) -> None:
    out = out or sys.stdout
    steps = result["steps"]
    fixed = result["fixed"]
    print(f"journal: {result['path']}", file=out)
    print(f"assistant steps: {len(steps)}   final context: {result['final_prompt']:,} tokens", file=out)
    print(f"fixed (system prompt + tool schemas): {fixed.get('system_and_tools', 0):,}"
          f"  of which tool schemas: {fixed.get('tool_schemas', 0):,}", file=out)

    by_cat: dict[str, float] = defaultdict(float)
    by_tool: dict[tuple[str, str], list[float]] = defaultdict(lambda: [0.0, 0])
    images: list = []
    for step in steps:
        if step.get("compacted"):
            by_cat.clear()
            by_tool.clear()
            images.clear()
            continue
        for p in step["parts"]:
            by_cat[p.category] += p.tokens
            slot = by_tool[(p.category, p.tool)]
            slot[0] += p.tokens
            slot[1] += 1
            images.extend(p.images)
    total = sum(by_cat.values()) + fixed.get("system_and_tools", 0)
    print("\ncontext at the last request, by category (tokens, share):", file=out)
    rows = [("system+tools", fixed.get("system_and_tools", 0))] + sorted(by_cat.items(), key=lambda kv: -kv[1])
    for name, tok in rows:
        print(f"  {name:<16} {tok:>9,.0f}  {100 * tok / max(total, 1):5.1f}%", file=out)
    if images:
        sizes = defaultdict(int)
        for s in images:
            sizes["unknown" if s is None else f"{s[0]}x{s[1]}"] += 1
        print("  images: " + ", ".join(f"{n} x {k}" for k, n in sorted(sizes.items(), key=lambda kv: -kv[1])), file=out)
    print("\ntool results by tool (text + images):", file=out)
    per_tool: dict[str, list[float]] = defaultdict(lambda: [0.0, 0, 0.0])
    for (cat, tool), (tok, n) in by_tool.items():
        if cat in ("tool_text", "images"):
            per_tool[tool][0] += tok
            if cat == "tool_text":
                per_tool[tool][1] += n
            else:
                per_tool[tool][2] += tok
    for tool, (tok, n, img) in sorted(per_tool.items(), key=lambda kv: -kv[1][0])[:25]:
        extra = f"  (images {img:,.0f})" if img else ""
        print(f"  {tool:<28} {n:>3} results {tok:>8,.0f}{extra}", file=out)

    if pass_tool:
        print(f"\ngrowth per pass (a pass ends at each `{pass_tool}` call):", file=out)
        start = steps[0]["prompt"] if steps else 0
        n = 0
        for step in steps:
            if pass_tool in step["tools"]:
                n += 1
                print(f"  pass {n}: +{step['prompt'] - start:,} tokens (context {step['prompt']:,})", file=out)
                start = step["prompt"]

    if show_steps:
        print("\nstep  context   added  thinking  out  tool_text  images  reminders  calls", file=out)
        for step in steps:
            cats = defaultdict(float)
            for p in step["parts"]:
                cats[p.category] += p.tokens
            mark = " [compacted]" if step.get("compacted") else ""
            print(f"{step['index']:>4} {step['prompt']:>8,} {step['added']:>7,} {cats['thinking']:>8,.0f}"
                  f" {cats['assistant_out']:>5,.0f} {cats['tool_text']:>9,.0f} {cats['images']:>7,.0f}"
                  f" {cats['reminders']:>9,.0f}  {','.join(t or '?' for t in step['tools'])}{mark}", file=out)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("journal", type=Path, help="OMP session journal (.jsonl)")
    ap.add_argument("--steps", action="store_true", help="print the growth of every step")
    ap.add_argument("--pass-tool", default=None, help="tool whose calls end a refinement pass, e.g. save_part")
    ap.add_argument("--json", action="store_true", help="print the per-category totals as JSON")
    args = ap.parse_args(argv)
    result = audit(args.journal, args.pass_tool)
    if args.json:
        cats: dict[str, float] = defaultdict(float)
        for step in result["steps"]:
            if step.get("compacted"):
                cats.clear()
                continue
            for p in step["parts"]:
                cats[p.category] += p.tokens
        print(json.dumps({"final_prompt": result["final_prompt"], "fixed": result["fixed"],
                          "categories": {k: round(v) for k, v in cats.items()}}, indent=2))
    else:
        summarize(result, args.steps, args.pass_tool)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

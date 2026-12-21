"""tools/agent_context_audit.py splits a journal's exact context growth by category."""

from __future__ import annotations

import base64
import json
import struct
import zlib
from pathlib import Path

from tools import agent_context_audit as audit


def _png(width: int, height: int) -> str:
    raw = b"\x89PNG\r\n\x1a\n" + struct.pack(">I", 13) + b"IHDR" + struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    raw += struct.pack(">I", zlib.crc32(raw[12:29]))
    return base64.b64encode(raw).decode()


def _write(path: Path, rows: list[dict]) -> Path:
    parent = None
    with path.open("w", encoding="utf-8") as fh:
        for i, row in enumerate(rows):
            row = {"id": f"e{i}", "parentId": parent, **row}
            parent = row["id"]
            fh.write(json.dumps(row) + "\n")
    return path


def _assistant(prompt: int, output: int, reasoning: int, calls: list[str], thinking: str = "t") -> dict:
    content = [{"type": "thinking", "thinking": thinking}] if reasoning else []
    content += [{"type": "toolCall", "id": f"c{n}", "name": n, "arguments": {}} for n in calls]
    return {"type": "message", "message": {
        "role": "assistant", "content": content,
        "usage": {"input": 4, "cacheRead": prompt - 4, "cacheWrite": 0, "output": output,
                  "reasoningTokens": reasoning},
        "contextSnapshot": {"promptTokens": prompt, "nonMessageTokens": 1000,
                            "toolSchemaTokens": 800, "compactionEpoch": 0}}}


def _result(tool: str, text: str, image: str | None = None) -> dict:
    content = [{"type": "text", "text": text}]
    if image:
        content.append({"type": "image", "mimeType": "image/png", "data": image})
    return {"type": "message", "message": {"role": "toolResult", "toolName": tool, "content": content}}


def test_growth_is_split_exactly_between_output_and_results(tmp_path):
    journal = _write(tmp_path / "s.jsonl", [
        {"type": "session"},
        {"type": "message", "message": {"role": "user", "content": [{"type": "text", "text": "build"}]}},
        _assistant(1100, 300, 200, ["describe_part"]),
        _result("describe_part", "x" * 3600),
        _assistant(2400, 100, 0, ["render_part", "save_part"]),
        _result("render_part", "caption", _png(750, 400)),
        _result("save_part", "ok"),
        _assistant(3200, 50, 0, []),
    ])
    result = audit.audit(journal)
    steps = result["steps"]
    assert [s["prompt"] for s in steps] == [1100, 2400, 3200]
    assert result["fixed"] == {"system_and_tools": 1000, "tool_schemas": 800}
    # The second request grew by 1300: 300 of it the first reply, the rest its result.
    cats = {}
    for p in steps[1]["parts"]:
        cats[p.category] = cats.get(p.category, 0) + p.tokens
    assert cats["thinking"] == 200 and cats["assistant_out"] == 100
    assert abs(cats["tool_text"] - 1000) < 1e-6
    # An image is weighted by its pixels (750x400 -> 400 tokens) against the caption text.
    image = [p for p in steps[2]["parts"] if p.category == "images"]
    assert image and image[0].images == [(750, 400)]
    assert image[0].tokens > sum(p.tokens for p in steps[2]["parts"] if p.category == "tool_text")


def test_report_lists_passes_and_categories(tmp_path, capsys):
    journal = _write(tmp_path / "s.jsonl", [
        {"type": "message", "message": {"role": "user", "content": "go"}},
        _assistant(1100, 10, 0, ["save_part"]),
        _result("save_part", "saved"),
        _assistant(1500, 10, 0, ["save_part"]),
        _result("save_part", "saved"),
        _assistant(1900, 10, 0, []),
    ])
    assert audit.main([str(journal), "--steps", "--pass-tool", "save_part"]) == 0
    out = capsys.readouterr().out
    assert "system+tools" in out and "pass 1: +400" in out and "pass 2: +400" in out


def test_image_tokens_fit_the_long_side():
    assert audit.image_tokens((750, 400)) == 400
    assert audit.image_tokens((3136, 1568)) == audit.image_tokens((1568, 784))


def _sizes(refs, data, notes=()):
    entry = _result("render_part", "iso")
    message = entry["message"]
    message["details"] = {"images": refs, "image_notes": list(notes)}
    message["content"].extend({"type": "image", "mimeType": "image/png", "data": value}
                              for value in data)
    return [part.images[0] for part in audit._message_parts(entry, None) if part.images]


def test_dimensions_fall_back_to_unambiguous_delivered_metadata():
    missing = audit.BLOB_PREFIX + "0" * 64
    good = {"kind": "image", "path": "/source.png", "mime": "image/png", "width": 1024, "height": 436}
    dropped = dict(good, path="/gone.png", width=200, delivered=False)
    assert _sizes([good], [missing]) == [(1024, 436)]
    assert _sizes([good], [_png(500, 400)]) == [(500, 400)]
    assert _sizes([dropped, good], [missing], ["[image not attached: /gone.png is unreadable]"]) == [(1024, 436)]
    assert _sizes([dropped], []) == []
    assert _sizes([good], [""]) == []
    # Without an explicit failure marker a count mismatch is ambiguous.
    assert _sizes([dict(dropped, delivered=True), good], [missing]) == [None]
    for bad in (dict(good, height=0), dict(good, width=True), dict(good, mime="image/jpeg")):
        assert _sizes([bad], [missing]) == [None]


def test_dimensions_use_sent_size_for_reencoded_render():
    missing = audit.BLOB_PREFIX + "0" * 64
    ref = {"kind": "image", "path": "/large sheet.png", "mime": "image/png", "width": 4000, "height": 3000}
    note = "[image /large sheet.png sent as 1568x1176 image/png (original 4000x3000) to fit model image limits]"
    assert _sizes([ref], [missing], [note]) == [(1568, 1176)]
    assert _sizes([ref], [missing]) == [None]
    assert _sizes([ref], [missing], [note[:45]]) == [None]
    assert _sizes([ref], [missing], [note.replace("large", "other")]) == [None]


def test_blob_read_is_bounded_and_confined(tmp_path, monkeypatch):
    import io

    name = "a" * 64
    (tmp_path / name).touch()
    reads = []

    class Header(io.BytesIO):
        def read(self, n=-1):
            reads.append(n)
            return super().read(n)

    monkeypatch.setattr(Path, "open", lambda *args, **kwargs: Header(base64.b64decode(_png(300, 200))))
    assert audit._image_size(audit.BLOB_PREFIX + name, tmp_path) == (300, 200)
    assert audit._image_size(audit.BLOB_PREFIX + str(tmp_path / name), tmp_path) is None
    assert reads == [65536]


def test_truncated_header_and_unfinished_journal_line(tmp_path, capsys):
    for raw in (b"\x89PNG\r\n\x1a\n", b"\xff\xd8\xff\xc0", b"RIFF....WEBPVP8X",
                b"RIFF....WEBPVP8 ", b"RIFF....WEBPVP8L"):
        assert audit._image_size(base64.b64encode(raw).decode(), None) is None
    assert audit._image_size(_png(0, 0), None) is None
    journal = _write(tmp_path / "s.jsonl", [_assistant(1100, 10, 0, [])])
    with journal.open("ab") as f:
        f.write(b'{"id": "partial \xe2')
    assert audit.audit(journal)["steps"][0]["prompt"] == 1100
    assert "incomplete" in capsys.readouterr().err

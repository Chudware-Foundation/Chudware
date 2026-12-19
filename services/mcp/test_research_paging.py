"""research_datasheet_fetch / research_fetch_page return long text in parts (#368)."""
from __future__ import annotations

import json

from mcp.server.fastmcp import FastMCP

from services import research
from services.mcp import research_tools


def _tools(monkeypatch, content: str) -> dict:
    page = {"ok": True, "url": "u", "title": "DRV8876", "content": content}
    monkeypatch.setattr(research, "datasheet_fetch", lambda source, tier="datasheet": dict(page))
    monkeypatch.setattr(research, "fetch_page", lambda url, tier="datasheet": dict(page))
    monkeypatch.setattr(research_tools, "_DATASHEETS", research_tools.OrderedDict())
    mcp = FastMCP("t")
    research_tools.register_research_tools(mcp)
    return {t.name: t.fn for t in mcp._tool_manager.list_tools()}


def test_a_long_datasheet_comes_in_parts_and_find_jumps_to_a_section(monkeypatch) -> None:
    text = "intro " * 9000 + "7.5 Electrical Characteristics VM 4.5 V" + " tail" * 4000
    tools = _tools(monkeypatch, text)
    first = json.loads(tools["research_datasheet_fetch"](source="drv8876.pdf"))
    assert first["offset"] == 0 and len(first["content"]) == research_tools._PAGE_CHARS
    assert first["content_chars"] == len(text) and first["next_offset"] == 40000
    rest = json.loads(tools["research_datasheet_fetch"](source="drv8876.pdf",
                                                        offset=first["next_offset"]))
    assert first["content"] + rest["content"] == text[:80000]
    hit = json.loads(tools["research_fetch_page"](url="u", find="electrical characteristics",
                                                   limit=100))
    assert hit["content"].startswith("Electrical Characteristics") and hit["next_offset"]
    miss = json.loads(tools["research_fetch_page"](url="u", find="nowhere"))
    assert "find_missing" in miss and miss["offset"] == 0


def test_the_next_part_of_a_datasheet_is_not_extracted_again(monkeypatch) -> None:
    calls = []

    def fetch(source, tier="datasheet"):
        calls.append(source)
        return {"ok": True, "content": "x" * 90000}

    monkeypatch.setattr(research, "datasheet_fetch", fetch)
    monkeypatch.setattr(research_tools, "_DATASHEETS", research_tools.OrderedDict())
    mcp = FastMCP("t")
    research_tools.register_research_tools(mcp)
    tool = {t.name: t.fn for t in mcp._tool_manager.list_tools()}["research_datasheet_fetch"]
    for offset in (0, 40000, 80000):
        json.loads(tool(source="a.pdf", offset=offset))
    assert calls == ["a.pdf"]

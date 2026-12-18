"""Source extraction for the advertised tool audit."""
from __future__ import annotations

import ast
from unittest.mock import patch

import pytest

from scripts import advertised_tool_audit as audit


def test_one_parse_keeps_docstring_owners_and_both_advertisement_forms(tmp_path, monkeypatch):
    monkeypatch.setattr(audit, "REPO", str(tmp_path))
    source = tmp_path / "catalog.py"
    source.write_text(
        '"""Internal notes about `hidden_tool`."""\n'
        '@mcp.tool(name="public_tool")\n'
        'async def private_name():\n'
        '    """Call `other_tool` after `public_tool`."""\n'
        '    return {"hint": ["Use `first_tool`", "short"]}\n'
        'def plain_tool():\n'
        '    """Call `next_tool`."""\n'
        '    return reply(guidance="Try `another_tool`")\n',
        encoding="utf-8",
    )
    with patch.object(audit.ast, "parse", wraps=ast.parse) as parse:
        strings, advertisements = audit.file_strings(source.name)
    parse.assert_called_once()
    assert sorted(strings) == sorted([
        ("public_tool", 2, None),
        ("Call `other_tool` after `public_tool`.", 4, "public_tool"),
        ("Use `first_tool`", 5, None),
        ("Call `next_tool`.", 7, "plain_tool"),
        ("Try `another_tool`", 8, None),
    ])
    assert sorted(advertisements) == sorted([
        ("hint", "Use `first_tool`", 5),
        ("hint", "short", 5),
        ("guidance", "Try `another_tool`", 8),
    ])


def test_invalid_source_is_an_error(tmp_path, monkeypatch):
    monkeypatch.setattr(audit, "REPO", str(tmp_path))
    source = tmp_path / "bad_tool.py"
    source.write_text("def unfinished(", encoding="utf-8")
    with pytest.raises(SyntaxError) as caught:
        audit.file_strings(source.name)
    assert caught.value.filename == source.name

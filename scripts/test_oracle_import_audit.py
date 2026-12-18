"""The import audit must still see imports in every statement container."""
from __future__ import annotations

import ast

from scripts import oracle_import_audit as audit


def test_import_traversal_matches_full_walk():
    tree = ast.parse("""
import os, engine.parts as parts
from .engine import relative
class Nested:
    async def run(self, data):
        for row in data:
            if row:
                from engine_oracle.geom import radius as r
        else:
            import engine
        try:
            with context():
                import other
        except ValueError:
            import engine.fallback
        finally:
            match data:
                case [value] if value > 0:
                    import engine_oracle.tools
""")
    expected = [n for n in ast.walk(tree) if isinstance(n, (ast.Import, ast.ImportFrom))]
    assert list(audit._import_statements(tree)) == expected
    assert sorted(target for _, target in audit.oracle_targets(tree)) == [
        "engine", "engine.fallback", "engine.geom", "engine.geom.radius", "engine.parts", "engine.tools",
    ]


def test_syntax_errors_still_fail_without_imports(tmp_path, monkeypatch, capsys):
    monkeypatch.setattr(audit, "REPO", str(tmp_path))
    monkeypatch.setattr(audit, "SCAN_ROOTS", ("services",))
    folder = tmp_path / "services"
    folder.mkdir()
    (folder / "invalid.py").write_text("result = [", encoding="utf-8")
    assert audit.main() == 1
    output = capsys.readouterr().out
    assert "invalid.py" in output and "SyntaxError" in output

"""Output of outside programs is decoded as UTF-8, never with the Windows ANSI code page.

hostd starts its workers in UTF-8 mode, but an MCP server started by another client runs
with Python's defaults. On Windows ``text=True`` then means cp1252: a curly quote or a
name such as Łukasz raises in subprocess's reader thread and ``stdout`` becomes None.
"""
from __future__ import annotations

import ast
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

SERVICES = Path(__file__).resolve().parent
# These run Chudware's own Python, whose piped output follows the same locale as the parent.
PYTHON_CHILDREN = {"browser/driver.py", "installer/provision.py", "kernel_exec.py"}


def _is_test(path: Path) -> bool:
    return (path.name.startswith("test_") or path.name.endswith("_test.py")
            or path.name == "conftest.py" or "tests" in path.parts)


def test_text_subprocesses_name_their_encoding():
    missing = []
    for path in sorted(SERVICES.rglob("*.py")):
        relative = path.relative_to(SERVICES)
        if _is_test(relative) or relative.as_posix() in PYTHON_CHILDREN:
            continue
        for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
            if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                    and ast.unparse(node.func.value) == "subprocess"):
                names = {keyword.arg for keyword in node.keywords}
                if names & {"text", "universal_newlines"} and "encoding" not in names:
                    missing.append(f"{relative.as_posix()}:{node.lineno}")
    assert not missing, (
        'pass encoding="utf-8", errors="replace" instead of text=True: ' + ", ".join(missing))


def _in_ansi_mode(code: str, *args: str):
    """The JSON that *code* prints in a Python without UTF-8 mode, as an MCP client starts it."""
    reply = subprocess.run(
        [sys.executable, "-c", code, *args], cwd=SERVICES.parent, capture_output=True,
        encoding="utf-8", timeout=60, env={**os.environ, "PYTHONUTF8": "0"})
    assert reply.returncode == 0, reply.stderr
    return json.loads(reply.stdout)


def test_daemon_report_keeps_a_path_outside_the_ansi_code_page():
    path = "C:/Users/Łukasz Ágoston/Chudware"
    script = f"import sys; sys.stdout.buffer.write({path!r}.encode('utf-8'))"
    reply = _in_ansi_mode(
        "import json, sys; from pathlib import Path; from services.mcp import daemon_bridge; "
        "print(json.dumps(daemon_bridge._hostd_cli("
        "Path(sys.executable), '-c', sys.argv[1], timeout=30)))", script)
    assert reply[:2] == [0, path], reply


@pytest.mark.skipif(shutil.which("git") is None, reason="git is not installed")
def test_git_log_keeps_text_outside_the_ansi_code_page(tmp_path):
    author, subject = "Łukasz Ágoston", "Use the “long” Ø8 → Ø10 bore"
    git = ["git", "-C", str(tmp_path), "-c", "user.email=a@example.invalid",
           "-c", f"user.name={author}", "-c", "commit.gpgsign=false"]
    subprocess.run([*git, "init", "-q"], check=True)
    subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", subject], check=True)
    log = _in_ansi_mode("import json, sys; from services.plm import gitscm; "
                        "print(json.dumps(gitscm.log(sys.argv[1])))", str(tmp_path))
    assert [(c["author"], c["subject"]) for c in log["commits"]] == [(author, subject)]

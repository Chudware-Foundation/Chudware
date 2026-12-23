"""Every program we start gets a chosen environment (services/outside_env.py)."""
from __future__ import annotations

import ast
import sys
import webbrowser
from pathlib import Path

import pytest

from services import open_url, packaged

SERVICES = Path(__file__).parent
# Files whose launches without env= are right as they are, and why.
INHERITS = {
    "agent/omp_host.py": "the copilot runtime, which starts our MCP server",
    "agent/omp_runtime.py": "the copilot runtime; system commands of macOS and Windows",
    "agent/request_context.py": "passes on its caller's arguments",
    "browser/cef_client.py": "our browser",
    "formats/formats_dwg.py": "macOS and Windows branches",
    "installer/build_msi.py": "Windows build script",
    "installer/build_msix.py": "Windows build script",
    "installer/build_release.py": "Windows build script",
    "installer/setup_file_assoc.py": "runs from source, never in a package",
    "kernel_exec.py": "our engine",
    "manufacturing/slicer/prusaslicer.py": "taskkill on Windows",
    "mcp/daemon_bridge.py": "our daemon",
    "mcp/fs_tools.py": "taskkill on Windows",
    "mcp/sim_evidence_tools.py": "our mesher",
    "reveng/gaussian_jobs.py": "our own module",
    "sim/foam_runner.py": "WSL on Windows; the Linux launches pass env=",
}


def _launches_without_env(source: str) -> list[int]:
    return [node.lineno for node in ast.walk(ast.parse(source))
            if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
            and getattr(node.func.value, "id", "") == "subprocess"
            and node.func.attr in ("run", "Popen", "call", "check_call", "check_output")
            and not any(keyword.arg == "env" for keyword in node.keywords)]


def test_no_outside_program_inherits_the_packages_library_folders():
    found = {}
    for path in SERVICES.rglob("*.py"):
        name = path.relative_to(SERVICES).as_posix()
        if path.name.startswith("test_") or path.name == "conftest.py" or name in INHERITS:
            continue
        if lines := _launches_without_env(path.read_text(encoding="utf-8")):
            found[name] = lines
    assert not found, "pass env=outside_env(), or add the file to INHERITS with the reason"


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="Linux launcher only")
def test_a_package_opens_the_browser_without_its_own_libraries(tmp_path, monkeypatch):
    calls = []
    monkeypatch.setattr(open_url.subprocess, "Popen", lambda argv, **options: calls.append((argv, options["env"])))
    monkeypatch.setattr(open_url.shutil, "which", lambda name: f"/usr/bin/{name}")
    monkeypatch.setattr(webbrowser, "open", lambda url: calls.append(url) or True)
    monkeypatch.setenv("LD_LIBRARY_PATH", f"{tmp_path}/usr/lib:/mine")
    monkeypatch.setattr(packaged, "payload_dir", lambda: None)
    assert open_url.open_url("https://example.com") and calls == ["https://example.com"]
    calls.clear()
    monkeypatch.setattr(packaged, "payload_dir", lambda: tmp_path / "usr/bin")
    assert open_url.open_url("https://example.com")
    [(argv, env)] = calls
    assert argv == ["/usr/bin/xdg-open", "https://example.com"] and env["LD_LIBRARY_PATH"] == "/mine"

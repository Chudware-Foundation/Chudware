#!/usr/bin/env python3
"""Aggregate standards gate for Chudware — runs the deterministic source-level checks and exits
non-zero if any fail. One command for pre-commit / CI.

    python scripts/check.py

Interpreter: Python >= 3.11 with the runtime audit imports available. The source parsers
need no engine/OCCT build, but advertised_tool_audit imports the live services.mcp.tool_registry
and services.agent catalog (including their transitive dependencies). Use the runtime venv
provisioned by scripts/provision_venv.sh; CI supplies CHECK_PYTHON. requirements.txt is the
runtime dependency authority, not a promise that this aggregate gate is standard-library only.

Gates:
  - gui_lint icons+theme+stock : icon names exist in the atlas; no applyTheme(.,1.0f) HiDPI-collapse
                            bug; no unthemed ImGui widget where ui::kit has the app's own.
                            (The heuristic `scale` rule is a manual ratchet against
                            scripts/gui_lint_baseline.json; it is not wired into any gate.)
  - feature_surface_audit : every visible ribbon command routes to a real handler (no dead buttons).
  - parity_audit          : every explicit SW_PARITY_SPEC evidence pointer (compiler / op / rpc /
                            ribbon / pm_form) resolves to live code; a missing evidence source
                            or an empty harvest fails the gate.
  - agent_events_audit    : the aicad.agent_events/2 kind list (contracts/agent_events.json) matches
                            the Python emitter (services/agent/agent_events.py).
  - oracle_import_audit   : no import of the deleted engine/engine_oracle packages in services/,
                            scripts/ or tools/ outside scripts/oracle_import_allowlist.txt
                            (intentionally empty; thin-client ratchet).
  - tool_panel_sync       : the Settings → AI → Tools fallback catalog tables
                            (host/src/ui/tool_panel_tables.h) match their snapshot
                            (tools/gen_tool_panel_tables.py --check).
  - advertised_tool_audit : every tool NAMED to the model in a prompt_note / hint / guidance
                            string is actually reachable (in a CATEGORY_PACKS pack, a mode
                            floor or a role loadout) and actually exists.
  - portable_paths_audit  : every tracked path can actually be checked out on Windows and
                            macOS — no NTFS-reserved characters, no trailing dot/space, no
                            reserved device names, no case-only collisions.
  - release_tools_audit   : every outside program the app looks up is installed by setup
                            (services/installer/tools.lock.json) or a listed gap (AGENTS.md "Releases").
  - sbom_audit            : packaging/native_components.json, which the release's parts lists are
                            made from, names everything the native build downloads.
  - ui_shared_audit       : frozen UI vocabulary, icons and font assets agree with their manifest.
  - python_lock           : packaging/requirements-*.lock, the hashes releases install Python packages
                            by, were written from the current requirements files.
  - test_suite_audit      : every Python test file and C++ test belongs to a named suite.
  - build_audit           : nothing makes every build miss the compiler cache (date macros,
                            per-build values in compile flags), and releases still build
                            Release with LTO (docs/dev/fast-builds.md).

No tests run here. Run suites isolated with scripts/testbox.py, e.g.:
    scripts/testbox.py --suite agent
Pre-commit install: see scripts/hooks/pre-commit.
"""
from __future__ import annotations

import os
import subprocess
import sys

if __package__:
    from . import test_suites
else:
    import test_suites

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def audit_test_suites() -> int:
    try:
        manifest = test_suites.load()
        unowned = [path for path in test_suites.test_files()
                   if test_suites.pytest_suite(path, manifest) is None]
        native = test_suites.unowned_native_tests(manifest)
    except (OSError, ValueError) as exc:
        print(f"test suite manifest: {exc}")
        return 1
    if unowned:
        print("Python test files without a suite:")
        for path in unowned:
            print(f"  {path}")
    if native:
        print("C++ tests without a suite in scripts/test_suites.json:")
        for name in native:
            print(f"  {name}")
    if unowned or native:
        return 1
    print("All Python test files and C++ tests have a suite.")
    return 0



GATES = [
    ("gui_lint (icons)", ["scripts/gui_lint.py", "--rule", "icons"]),
    ("gui_lint (theme)", ["scripts/gui_lint.py", "--rule", "theme"]),
    ("gui_lint (stock)", ["scripts/gui_lint.py", "--rule", "stock"]),
    ("feature_surface_audit (ribbon -> handlers)", ["scripts/feature_surface_audit.py"]),
    ("parity_audit (spec <-> code drift)", ["scripts/parity_audit.py"]),
    ("agent_events_audit (event kinds)", ["scripts/agent_events_audit.py"]),
    ("oracle_import_audit (services/scripts/tools thin-client ratchet)", ["scripts/oracle_import_audit.py"]),
    ("tool_panel_sync (Settings → AI → Tools fallback tables)", ["tools/gen_tool_panel_tables.py", "--check"]),
    ("advertised_tool_audit (named tools are reachable)", ["scripts/advertised_tool_audit.py"]),
    ("release_tools_audit (releases install every program the app uses)", ["scripts/release_tools_audit.py"]),
    ("sbom_audit (parts lists name every native download)", ["packaging/generate_sbom.py", "--check"]),
    ("portable_paths_audit (tracked paths check out on Windows/macOS)", ["scripts/portable_paths_audit.py"]),
    ("ui_shared_audit (shared UI manifest and assets)", ["scripts/verify-ui-shared.py"]),
    ("python_lock (release package hashes match the requirements)", ["packaging/python_lock.py", "check"]),
    ("test_suite_audit (test ownership)", audit_test_suites),
    ("build_audit (cache-safe builds, optimized releases)", ["scripts/build_audit.py"]),
]


def main() -> int:
    # A piped Windows stdout defaults to cp1252, which cannot encode the gate titles.
    os.environ.setdefault("PYTHONIOENCODING", "utf-8")
    sys.stdout.reconfigure(encoding="utf-8")
    failures: list[tuple[str, int]] = []
    for name, args in GATES:
        print(f"\n=== {name} ===", flush=True)
        rc = args() if callable(args) else subprocess.run([sys.executable, *args], cwd=REPO).returncode
        if rc != 0:
            failures.append((name, rc))
    print("\n" + "=" * 64)
    if failures:
        for name, rc in failures:
            print(f"  FAIL  {name} (exit {rc})")
        print(f"\ncheck: {len(failures)} of {len(GATES)} gate(s) FAILED")
        return 1
    print(f"check: all {len(GATES)} gates PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
